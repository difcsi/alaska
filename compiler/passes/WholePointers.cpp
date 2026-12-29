#include <alaska/Passes.h>
#include <alaska/RefcountElision.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/IntrinsicInst.h>

using namespace llvm;

// The optimiser splits a copy at whatever members are accessed, so a pointer that shares its
// word with something else can reach the heap in pieces, or as a double: no store of a pointer
// is left to count. A word copied as a pointer is never split.

namespace {
struct Field {
  uint64_t off, size;
  alaska::TbaaKind kind;
  MDNode *tag;
};
struct Layout {
  Type *type = nullptr;
  uint64_t off = 0;
};
}  // namespace

static SmallVector<Field, 8> fieldsOf(MemTransferInst *I) {
  SmallVector<Field, 8> fields;
  auto *md = I->getMetadata(LLVMContext::MD_tbaa_struct);
  if (!md) return fields;
  for (unsigned k = 0; k + 2 < md->getNumOperands(); k += 3) {
    auto *tag = dyn_cast<MDNode>(md->getOperand(k + 2));
    fields.push_back({mdconst::extract<ConstantInt>(md->getOperand(k))->getZExtValue(),
        mdconst::extract<ConstantInt>(md->getOperand(k + 1))->getZExtValue(), alaska::tbaaKind(tag), tag});
  }
  return fields;
}

// What `p` points into, as far as the IR tells.
static Layout layoutOf(Value *p, const DataLayout &DL) {
  Layout best;
  uint64_t off = 0;
  while (true) {
    p = p->stripPointerCasts();
    if (auto *a = dyn_cast<AllocaInst>(p)) return {a->getAllocatedType(), off};
    if (auto *g = dyn_cast<GlobalVariable>(p)) return {g->getValueType(), off};
    auto *gep = dyn_cast<GEPOperator>(p);
    if (!gep) return best;
    APInt at(DL.getIndexTypeSizeInBits(gep->getType()), 0);
    if (!gep->accumulateConstantOffset(DL, at)) return best.type ? best : Layout{gep->getResultElementType(), off};
    if (at.isNegative()) return best;
    off += at.getZExtValue();
    if (gep->getSourceElementType()->isStructTy()) best = {gep->getSourceElementType(), off};
    p = gep->getPointerOperand();
  }
}

// What the type says of the word at `l`. A union's names one of its members only.
enum class Word { Number, Pointer, Union, Unknown };

static Word wordAt(Layout l, const DataLayout &DL) {
  while (l.type && l.type->isSized()) {
    if (auto *at = dyn_cast<ArrayType>(l.type)) {
      uint64_t n = DL.getTypeAllocSize(at->getElementType());
      if (at->getElementType()->isIntegerTy(8)) return Word::Unknown;  // a buffer
      if (n == 0 || l.off >= n * at->getNumElements()) return Word::Unknown;
      l = {at->getElementType(), l.off % n};
    } else if (auto *st = dyn_cast<StructType>(l.type)) {
      auto *sl = DL.getStructLayout(st);
      if (l.off >= sl->getSizeInBytes()) return Word::Unknown;
      if (st->hasName() && st->getName().startswith("union.") && l.off + 8 <= sl->getSizeInBytes())
        return Word::Union;
      unsigned k = sl->getElementContainingOffset(l.off);
      l = {st->getElementType(k), l.off - sl->getElementOffset(k)};
    } else {
      return l.type->isPtrOrPtrVectorTy() ? Word::Pointer : Word::Number;
    }
  }
  return Word::Unknown;
}

// The offsets of the words of `I` to copy as pointers.
static SmallVector<uint64_t, 4> pointerWords(MemTransferInst *I, uint64_t len, const DataLayout &DL) {
  SmallVector<uint64_t, 4> words;
  auto fields = fieldsOf(I);
  Layout d = layoutOf(I->getRawDest(), DL), s = layoutOf(I->getRawSource(), DL);
  // Of a type with a pointer in it, or unknown (1).
  uint64_t align = std::max(I->getDestAlign().valueOrOne(), I->getSourceAlign().valueOrOne()).value();
  for (uint64_t w = 0; w + 8 <= len; w += 8) {
    unsigned ptrs = 0, others = 0, unknown = 0;
    for (auto &f : fields) {
      if (f.off + f.size <= w || f.off >= w + 8) continue;
      if (f.kind == alaska::TbaaKind::Pointer) ptrs++;
      else others++;
      unknown += f.kind == alaska::TbaaKind::Unknown;
    }
    bool pointer = ptrs && (others || len == 8);
    if (!pointer && (fields.empty() || unknown)) {
      Word dw = wordAt({d.type, d.off + w}, DL), sw = wordAt({s.type, s.off + w}, DL);
      pointer = dw == Word::Union || sw == Word::Union ||
                (len == 8 && (align == 1 || align >= 8) && dw != Word::Number && sw != Word::Number);
    }
    if (pointer) words.push_back(w);
  }
  return words;
}

static void copyWhole(MemTransferInst *I, uint64_t len, ArrayRef<uint64_t> words) {
  IRBuilder<> b(I);
  Value *d = I->getRawDest(), *s = I->getRawSource();
  Align da = I->getDestAlign().valueOrOne(), sa = I->getSourceAlign().valueOrOne();
  auto aa = I->getAAMetadata();
  auto at = [&](Value *p, uint64_t o) { return o ? b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), p, o) : p; };
  auto rest = [&](uint64_t from, uint64_t to) {
    if (from == to) return;
    auto *c = b.CreateMemCpy(at(d, from), commonAlignment(da, from), at(s, from), commonAlignment(sa, from), to - from);
    c->setAAMetadata(aa.shift(from));
  };
  auto fields = fieldsOf(I);
  AAMDNodes word;
  word.Scope = aa.Scope;
  word.NoAlias = aa.NoAlias;
  if (len == 8 && fields.size() == 1) word.TBAA = fields[0].tag;
  uint64_t done = 0;
  for (uint64_t w : words) {
    rest(done, w);
    auto *v = b.CreateAlignedLoad(b.getPtrTy(), at(s, w), commonAlignment(sa, w));
    v->setAAMetadata(word);
    b.CreateAlignedStore(v, at(d, w), commonAlignment(da, w))->setAAMetadata(word);
    done = w + 8;
  }
  rest(done, len);
  I->eraseFromParent();
}

PreservedAnalyses AlaskaWholePointersPass::run(Module &M, ModuleAnalysisManager &AM) {
  auto &DL = M.getDataLayout();
  bool changed = false;
  for (auto &F : M) {
    for (auto &I : make_early_inc_range(instructions(F))) {
      auto *copy = dyn_cast<MemTransferInst>(&I);
      if (!copy || copy->isVolatile()) continue;
      auto *n = dyn_cast<ConstantInt>(copy->getLength());
      if (!n || (isa<MemMoveInst>(copy) && n->getZExtValue() != 8)) continue;
      if (copy->getDestAddressSpace() || copy->getSourceAddressSpace()) continue;
      auto words = pointerWords(copy, n->getZExtValue(), DL);
      if (words.empty()) continue;
      copyWhole(copy, n->getZExtValue(), words);
      changed = true;
    }
  }
  return changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}
