// RefcountMark.cpp - the reference-count markers (alaska/RefcountMarkers.h), put in
// before the optimizer.
//
// alaska-refcount-mark runs in the driver's opt run, ahead of -O3. Around each store
// of a pointer into memory that is not a stack slot it loads the slot's old value
// before and calls alaska.rc.store(slot, old, new) after; around each byte copy it
// calls alaska.rc.copy before and alaska.rc.copied after, or, for a struct copy
// whose !tbaa.struct names its fields, loads each pointer field's old value before
// and calls alaska.rc.field(slot, old) after. -O3
// then moves, merges and vectorises the stores with the markers in place: a pointer
// copy loop's markers become one alaska.rc.store.v4 beside its `store <4 x ptr>`, a
// struct copy's follow the `store i64` it is turned into.
//
// alaska-refcount-prune runs at -O3's peephole points: a marker whose slot inlining
// has shown to be a stack slot would be dropped at lowering anyway, and until then
// it keeps SROA from taking the alloca apart.

#include <alaska/Passes.h>
#include <alaska/RefcountElision.h>
#include <alaska/RefcountMarkers.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/ADT/Triple.h>
#include <llvm/Analysis/MemoryBuiltins.h>
#include <llvm/Analysis/TargetLibraryInfo.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/Analysis/VectorUtils.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/Support/ModRef.h>
#include <llvm/Transforms/Utils/BuildLibCalls.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>

using namespace llvm;

namespace alaska {

// The vector forms declared: AVX2 holds 4 pointers; the vectoriser may interleave.
static const unsigned kLanes[] = {2, 4, 8};

RcMarker rcMarkerKind(const CallBase *cb) {
  auto *f = cb->getCalledFunction();
  if (!f) return RcMarker::None;
  StringRef n = f->getName();
  if (!n.startswith("alaska.rc.")) return RcMarker::None;
  if (n == kRcStore) return RcMarker::Store;
  if (n == kRcCopy) return RcMarker::Copy;
  if (n == kRcCopied) return RcMarker::Copied;
  if (n == kRcField) return RcMarker::Field;
  if (n.startswith(kRcStoreMasked)) return RcMarker::MaskedStore;
  if (n.startswith(kRcStoreVector)) return RcMarker::VectorStore;
  return RcMarker::None;
}

static std::string vectorForm(bool masked, unsigned n) {
  return std::string(masked ? kRcStoreMasked : kRcStoreVector) + std::to_string(n);
}

static void markerAttrs(Function *f, MemoryEffects me) {
  f->setDoesNotThrow();
  f->setWillReturn();
  f->setDoesNotFreeMemory();
  f->setNoSync();
  f->setMemoryEffects(me);
}

FunctionCallee rcStoreMarker(Module &M) {
  if (auto *f = M.getFunction(kRcStore)) return f;
  auto &ctx = M.getContext();
  auto *ptrTy = PointerType::getUnqual(ctx);
  auto *voidTy = Type::getVoidTy(ctx);
  auto *f = Function::Create(FunctionType::get(voidTy, {ptrTy, ptrTy, ptrTy}, false),
                             GlobalValue::ExternalLinkage, kRcStore, M);
  // Reads the slot, so the store before it stays (followed by a free, it would not);
  // never what the values point to.
  markerAttrs(f, MemoryEffects::argMemOnly(ModRefInfo::Ref) | MemoryEffects::inaccessibleMemOnly());
  f->addParamAttr(0, Attribute::NoCapture);
  f->addParamAttr(0, Attribute::ReadOnly);
  for (unsigned a : {1, 2}) {
    f->addParamAttr(a, Attribute::NoCapture);
    f->addParamAttr(a, Attribute::ReadNone);
  }
  // The vector forms. Argmem does not cover a vector of slots: they read anything.
  SmallVector<GlobalValue *, 6> forms;
  for (unsigned n : kLanes) {
    for (bool masked : {false, true}) {
      auto *vt = FixedVectorType::get(ptrTy, n);
      SmallVector<Type *, 4> params{vt, vt, vt};
      if (masked) params.push_back(FixedVectorType::get(Type::getInt1Ty(ctx), n));
      auto *v = Function::Create(FunctionType::get(voidTy, params, false),
                                 GlobalValue::ExternalLinkage, vectorForm(masked, n), M);
      markerAttrs(v, MemoryEffects::readOnly() | MemoryEffects::inaccessibleMemOnly());
      forms.push_back(v);
    }
  }
  // Unused until the vectoriser calls them; global DCE would drop them first.
  appendToCompilerUsed(M, forms);
  return f;
}

FunctionCallee rcCopyMarker(Module &M) {
  if (auto *f = M.getFunction(kRcCopy)) return f;
  auto &ctx = M.getContext();
  auto *ptrTy = PointerType::getUnqual(ctx);
  auto *f = Function::Create(
      FunctionType::get(Type::getVoidTy(ctx), {ptrTy, ptrTy, Type::getInt64Ty(ctx)}, false),
      GlobalValue::ExternalLinkage, kRcCopy, M);
  // The scans read both ranges.
  markerAttrs(f, MemoryEffects::argMemOnly(ModRefInfo::Ref) | MemoryEffects::inaccessibleMemOnly());
  for (unsigned a : {0, 1}) {
    f->addParamAttr(a, Attribute::NoCapture);
    f->addParamAttr(a, Attribute::ReadOnly);
  }
  return f;
}

// "vector-function-abi-variant": the loop vectoriser widens a call only to a form
// named here (and declared).
static std::string vectorVariants() {
  std::string s;
  for (unsigned n : kLanes) {
    for (bool masked : {false, true}) {
      if (!s.empty()) s += ",";
      s += std::string("_ZGV_LLVM_") + (masked ? "M" : "N") + std::to_string(n) + "vvv_" +
           kRcStore + "(" + vectorForm(masked, n) + ")";
    }
  }
  return s;
}

CallInst *emitRcStore(IRBuilder<> &b, Value *slot, Value *old, Value *nw) {
  Module &M = *b.GetInsertBlock()->getModule();
  auto *c = b.CreateCall(rcStoreMarker(M), {slot, old, nw});
  c->addFnAttr(Attribute::get(M.getContext(), "vector-function-abi-variant", vectorVariants()));
  return c;
}

CallInst *emitRcCopy(IRBuilder<> &b, Value *dst, Value *src, Value *bytes) {
  Module &M = *b.GetInsertBlock()->getModule();
  return b.CreateCall(rcCopyMarker(M), {dst, src, b.CreateZExtOrTrunc(bytes, b.getInt64Ty())});
}

FunctionCallee rcCopiedMarker(Module &M) {
  if (auto *f = M.getFunction(kRcCopied)) return f;
  auto &ctx = M.getContext();
  auto *ptrTy = PointerType::getUnqual(ctx);
  auto *f = Function::Create(FunctionType::get(Type::getVoidTy(ctx), {ptrTy, ptrTy}, false),
                             GlobalValue::ExternalLinkage, kRcCopied, M);
  // Reads the destination, so the copy before it stays.
  markerAttrs(f, MemoryEffects::argMemOnly(ModRefInfo::Ref) | MemoryEffects::inaccessibleMemOnly());
  f->addParamAttr(0, Attribute::NoCapture);
  f->addParamAttr(0, Attribute::ReadOnly);
  f->addParamAttr(1, Attribute::NoCapture);
  f->addParamAttr(1, Attribute::ReadNone);
  return f;
}

CallInst *emitRcCopied(IRBuilder<> &b, Value *dst, Value *src) {
  return b.CreateCall(rcCopiedMarker(*b.GetInsertBlock()->getModule()), {dst, src});
}

CallInst *emitRcField(IRBuilder<> &b, Value *slot, Value *old) {
  Module &M = *b.GetInsertBlock()->getModule();
  auto *f = M.getFunction(kRcField);
  if (!f) {
    auto &ctx = M.getContext();
    auto *ptrTy = PointerType::getUnqual(ctx);
    f = Function::Create(FunctionType::get(Type::getVoidTy(ctx), {ptrTy, ptrTy}, false),
                         GlobalValue::ExternalLinkage, kRcField, M);
    // Reads the slot, so the copy before it stays; never what the value points to.
    markerAttrs(f, MemoryEffects::argMemOnly(ModRefInfo::Ref) | MemoryEffects::inaccessibleMemOnly());
    f->addParamAttr(0, Attribute::NoCapture);
    f->addParamAttr(0, Attribute::ReadOnly);
    f->addParamAttr(1, Attribute::NoCapture);
    f->addParamAttr(1, Attribute::ReadNone);
  }
  return b.CreateCall(f, {slot, old});
}

// A builder just after `I`, at its location.
static void setAfter(IRBuilder<> &b, Instruction *I) {
  b.SetInsertPoint(I->getNextNode());
  b.SetCurrentDebugLocation(I->getDebugLoc());
}

Value *rcSlotBase(Value *slot) {
  Value *v = slot;
  while (v->getType()->isVectorTy()) {
    v = v->stripPointerCasts();
    if (auto *gep = dyn_cast<GEPOperator>(v))
      v = gep->getPointerOperand();
    else if (auto *s = getSplatValue(v))
      v = s;
    else
      return v;
  }
  return underlyingThroughTranslate(v);
}

bool rcStackSlot(Value *slot) {
  Value *u = rcSlotBase(slot);
  if (isa<AllocaInst>(u)) return true;
  if (auto *arg = dyn_cast<Argument>(u)) return arg->hasStructRetAttr();
  return false;
}

// A store marker per lane of a vector store, `old` loaded before it.
static void markLanes(IRBuilder<> &b, Value *slot, Value *old, Value *nw, Value *mask) {
  auto *ptrTy = b.getPtrTy();
  auto *null = ConstantPointerNull::get(ptrTy);
  unsigned n = cast<FixedVectorType>(nw->getType())->getNumElements();
  for (unsigned i = 0; i < n; i++) {
    Value *o = b.CreateExtractElement(old, i), *v = b.CreateExtractElement(nw, i);
    if (!v->getType()->isPointerTy()) v = b.CreateIntToPtr(v, ptrTy);
    if (mask) {
      Value *on = b.CreateExtractElement(mask, i);
      o = b.CreateSelect(on, o, null);
      v = b.CreateSelect(on, v, null);
    }
    emitRcStore(b, b.CreateConstGEP1_64(ptrTy, slot, i), o, v);
  }
}

// A store of a pointer (or, late, of a pointer-sized integer, as -O3 copies a
// one-pointer struct) into memory that is not a stack slot.
static void markStore(StoreInst *S, bool late) {
  Value *slot = S->getPointerOperand(), *nw = S->getValueOperand();
  Type *t = nw->getType();
  Type *et = t->getScalarType();
  if (!et->isPointerTy() && !(late && et->isIntegerTy(64))) return;
  if (t->isVectorTy() && !isa<FixedVectorType>(t)) return;
  if (rcStackSlot(slot)) return;
  IRBuilder<> b(S), a(S->getContext());
  setAfter(a, S);
  auto *ptrTy = b.getPtrTy();
  if (!t->isVectorTy()) {
    auto *old = b.CreateAlignedLoad(ptrTy, slot, S->getAlign(), "rc.old");
    if (S->isAtomic()) old->setAtomic(AtomicOrdering::Monotonic, S->getSyncScopeID());
    if (et->isPointerTy()) old->copyMetadata(*S, {LLVMContext::MD_tbaa});
    if (!et->isPointerTy()) nw = a.CreateIntToPtr(nw, ptrTy);
    emitRcStore(a, slot, old, nw);
    return;
  }
  auto *vt = FixedVectorType::get(ptrTy, cast<FixedVectorType>(t)->getNumElements());
  markLanes(a, slot, b.CreateAlignedLoad(vt, slot, S->getAlign(), "rc.old"), nw, nullptr);
}

// The pointer fields and the char runs (arrays, a union's bytes: anything may be in
// those) of a struct copy of `bytes` bytes, from its !tbaa.struct.
static bool structFields(MDNode *ts, uint64_t bytes, SmallVectorImpl<std::pair<uint64_t, MDNode *>> &ptrs,
                         SmallVectorImpl<std::pair<uint64_t, uint64_t>> &runs) {
  if (!ts || ts->getNumOperands() % 3) return false;
  for (unsigned i = 0; i < ts->getNumOperands(); i += 3) {
    auto *off = mdconst::dyn_extract<ConstantInt>(ts->getOperand(i));
    auto *size = mdconst::dyn_extract<ConstantInt>(ts->getOperand(i + 1));
    auto *tag = dyn_cast<MDNode>(ts->getOperand(i + 2));
    if (!off || !size || !tag) return false;
    uint64_t o = off->getZExtValue(), s = size->getZExtValue();
    if (o + s > bytes) return false;
    // An access tag, !{base type, access type, offset}; the access type's name.
    auto *access = tag->getNumOperands() >= 2 ? dyn_cast<MDNode>(tag->getOperand(1)) : nullptr;
    auto *name = access && access->getNumOperands() ? dyn_cast<MDString>(access->getOperand(0)) : nullptr;
    if (!name) return false;
    StringRef n = name->getString();
    // "any pointer" (clang 16), "p1 int" and kin (pointer TBAA, clang 19 on).
    bool pointer = n == "any pointer" || (n.size() > 2 && n[0] == 'p' && isDigit(n[1]));
    if (pointer && s == 8)
      ptrs.push_back({o, tag});
    else if (n == "omnipotent char" && s >= 8)
      runs.push_back({o, s});
    // Anything else (ints, floats, vtable pointers) holds no handle.
  }
  // A pointer a run covers (a union of both) is the run's; a union of two
  // pointers is listed twice.
  erase_if(ptrs, [&](auto &p) {
    for (auto [o, s] : runs)
      if (p.first + 8 > o && p.first < o + s) return true;
    return false;
  });
  llvm::sort(ptrs, [](auto &a, auto &b) { return a.first < b.first; });
  ptrs.erase(std::unique(ptrs.begin(), ptrs.end(), [](auto &a, auto &b) { return a.first == b.first; }),
             ptrs.end());
  // Past a few fields the scans are smaller.
  return ptrs.size() + runs.size() <= 16;
}

// A byte copy onto `dst`. A struct copy whose !tbaa.struct lists its fields gets a
// field marker per pointer field (it may become loads and stores of those); any
// other copy a copy marker before and a copied marker after.
static void markCopy(Instruction *I, Value *dst, Value *src, Value *len, MDNode *ts, MaybeAlign da,
                     bool isVolatile) {
  if (rcStackSlot(dst)) return;
  IRBuilder<> b(I), a(I->getContext());
  setAfter(a, I);
  auto *cl = dyn_cast<ConstantInt>(len);
  SmallVector<std::pair<uint64_t, MDNode *>, 8> ptrs;
  SmallVector<std::pair<uint64_t, uint64_t>, 4> runs;
  if (!cl || isVolatile || !structFields(ts, cl->getZExtValue(), ptrs, runs)) {
    emitRcCopy(b, dst, src, len);
    emitRcCopied(a, dst, src);
    return;
  }
  auto *ptrTy = b.getPtrTy();
  for (auto [o, tag] : ptrs) {
    Value *d = b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), dst, o);
    auto *old = b.CreateAlignedLoad(ptrTy, d, commonAlignment(da.valueOrOne(), o), "rc.old");
    old->setMetadata(LLVMContext::MD_tbaa, tag);
    emitRcField(a, d, old);
  }
  for (auto [o, s] : runs) {
    Value *d = b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), dst, o);
    Value *s8 = b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), src, o);
    emitRcCopy(b, d, s8, b.getInt64(s));
    emitRcCopied(a, d, s8);
  }
}

// Calls to the libc copy functions.
static void markCopyCall(CallInst *C) {
  Function *callee = C->getCalledFunction();
  if (!callee) return;
  auto a = copyCallArgs(callee->getName());
  if (!a || C->arg_size() <= std::max({a->dst, a->src, a->len})) return;
  Value *dst = C->getArgOperand(a->dst), *src = C->getArgOperand(a->src), *len = C->getArgOperand(a->len);
  // A program may declare its own `memcpy` with other types (gcc's builtins-69.c).
  if (!dst->getType()->isPointerTy() || !src->getType()->isPointerTy() || !len->getType()->isIntegerTy())
    return;
  markCopy(C, dst, src, len, nullptr, MaybeAlign(), false);
}

// An llvm.masked.store of pointers (or, late, of pointer-sized integers): a marker
// per lane, off lanes storing null over null.
static void markMaskedStore(IntrinsicInst *ii, bool late) {
  Value *nw = ii->getArgOperand(0), *slot = ii->getArgOperand(1), *mask = ii->getArgOperand(3);
  auto *vt = dyn_cast<FixedVectorType>(nw->getType());
  if (!vt) return;
  Type *et = vt->getElementType();
  if (!et->isPointerTy() && !(late && et->isIntegerTy(64))) return;
  if (rcStackSlot(slot)) return;
  IRBuilder<> b(ii), a(ii->getContext());
  setAfter(a, ii);
  auto *pt = FixedVectorType::get(b.getPtrTy(), vt->getNumElements());
  auto align = cast<ConstantInt>(ii->getArgOperand(2))->getAlignValue();
  Value *old = b.CreateMaskedLoad(pt, slot, align, mask, nullptr, "rc.old");
  markLanes(a, slot, old, nw, mask);
}

static void markInstruction(Instruction *I, bool late) {
  if (auto *S = dyn_cast<StoreInst>(I)) return markStore(S, late);
  if (auto *mt = dyn_cast<MemTransferInst>(I))
    return markCopy(mt, mt->getRawDest(), mt->getRawSource(), mt->getLength(),
                    late ? nullptr : mt->getMetadata(LLVMContext::MD_tbaa_struct), mt->getDestAlign(),
                    mt->isVolatile());
  if (auto *ii = dyn_cast<IntrinsicInst>(I)) {
    if (ii->getIntrinsicID() == Intrinsic::masked_store) markMaskedStore(ii, late);
    return;
  }
  if (auto *C = dyn_cast<CallInst>(I)) return markCopyCall(C);
  auto *null = ConstantPointerNull::get(PointerType::getUnqual(I->getContext()));
  // Atomic exchanges: the old value is the one returned. A marker after.
  if (auto *rmw = dyn_cast<AtomicRMWInst>(I)) {
    if (rmw->getOperation() != AtomicRMWInst::Xchg || !rmw->getType()->isPointerTy()) return;
    if (rcStackSlot(rmw->getPointerOperand())) return;
    IRBuilder<> b(rmw->getContext());
    setAfter(b, rmw);
    emitRcStore(b, rmw->getPointerOperand(), rmw, rmw->getValOperand());
    return;
  }
  if (auto *cx = dyn_cast<AtomicCmpXchgInst>(I)) {
    if (!cx->getNewValOperand()->getType()->isPointerTy()) return;
    if (rcStackSlot(cx->getPointerOperand())) return;
    IRBuilder<> b(cx->getContext());
    setAfter(b, cx);
    Value *was = b.CreateExtractValue(cx, 0), *ok = b.CreateExtractValue(cx, 1);
    emitRcStore(b, cx->getPointerOperand(), b.CreateSelect(ok, was, null),
                b.CreateSelect(ok, cx->getNewValOperand(), null));
  }
}

static bool marksInto(Instruction &I) {
  return isa<StoreInst>(I) || isa<CallInst>(I) || isa<AtomicRMWInst>(I) || isa<AtomicCmpXchgInst>(I);
}

// The optimizer takes a load from fresh malloc memory for undef, and then picks any
// value for it: in `p = malloc(n); for (...) p->f = x;` the old value kept in a
// register, phi(undef, x), folds to x, and the marker incs and decs x alike, though
// the slot never held it. Declare the allocators' memory initialised (halloc zeroes
// it); where the optimizer still knows better, the call is no builtin. The library
// functions' attributes, which say so, are those -O3's first pass gives them.
static void initialisedAllocations(Module &M) {
  TargetLibraryInfoImpl tlii(Triple(M.getTargetTriple()));
  TargetLibraryInfo tli(tlii);
  auto *ptrTy = PointerType::getUnqual(M.getContext());
  for (auto &F : M)
    if (F.isDeclaration()) inferNonMandatoryLibFuncAttrs(F, tli);
  for (auto &F : M) {
    for (auto &I : instructions(F)) {
      auto *cb = dyn_cast<CallBase>(&I);
      if (!cb) continue;
      auto undef = [&] { return isa_and_nonnull<UndefValue>(getInitialValueOfAllocation(cb, &tli, ptrTy)); };
      if (!undef()) continue;
      if (Function *callee = cb->getCalledFunction()) {
        Attribute a = callee->getFnAttribute(Attribute::AllocKind);
        AllocFnKind k = a.isValid() ? a.getAllocKind() : AllocFnKind::Alloc;
        k &= ~AllocFnKind::Uninitialized;
        callee->removeFnAttr(Attribute::AllocKind);
        callee->addFnAttr(Attribute::get(M.getContext(), Attribute::AllocKind, uint64_t(k)));
      }
      cb->removeFnAttr(Attribute::AllocKind);
      if (undef()) cb->addFnAttr(Attribute::NoBuiltin);
    }
  }
}

// Functions whose stores are not counted: the runtime's, and the copy functions
// (their callers' copies are counted where they are made).
static bool unmarked(Function &F) {
  return F.isDeclaration() || F.getSection().startswith("$__ALASKA__") ||
         copyCallArgs(F.getName()).has_value();
}

void dropRcMarkersInto(Function &F, Value *alloca) {
  SmallVector<CallBase *, 8> dead;
  for (auto &I : instructions(F))
    if (auto *cb = dyn_cast<CallBase>(&I))
      if (rcMarkerKind(cb) != RcMarker::None && rcSlotBase(cb->getArgOperand(0)) == alloca)
        dead.push_back(cb);
  for (auto *c : dead) c->eraseFromParent();
}

void markRcStoresInto(Function &F, const SmallPtrSetImpl<Value *> &objs) {
  if (objs.empty() || unmarked(F)) return;
  SmallVector<Instruction *, 32> work;
  for (auto &I : instructions(F)) {
    Value *p = nullptr;
    if (auto *S = dyn_cast<StoreInst>(&I))
      p = S->getPointerOperand();
    else if (auto *mt = dyn_cast<MemTransferInst>(&I))
      p = mt->getRawDest();
    else if (auto *ii = dyn_cast<IntrinsicInst>(&I))
      p = ii->getIntrinsicID() == Intrinsic::masked_store ? ii->getArgOperand(1) : nullptr;
    else if (auto *C = dyn_cast<CallInst>(&I))
      if (auto *callee = C->getCalledFunction())
        if (auto a = copyCallArgs(callee->getName()))
          if (C->arg_size() > a->dst) p = C->getArgOperand(a->dst);
    if (p && p->getType()->isPointerTy() && objs.count(getUnderlyingObject(p))) work.push_back(&I);
  }
  for (auto *I : work) markInstruction(I, /*late=*/true);
}

}  // namespace alaska

using namespace alaska;

PreservedAnalyses RefcountMarkPass::run(Module &M, ModuleAnalysisManager &AM) {
  if (M.getNamedMetadata(kRcMarkedMD)) return PreservedAnalyses::all();
  M.getOrInsertNamedMetadata(kRcMarkedMD);
  initialisedAllocations(M);
  for (auto &F : M) {
    if (unmarked(F)) continue;
    SmallVector<Instruction *, 32> work;
    for (auto &I : instructions(F))
      if (marksInto(I)) work.push_back(&I);
    for (auto *I : work) markInstruction(I, /*late=*/false);
  }
  return PreservedAnalyses::none();
}

PreservedAnalyses RefcountPrunePass::run(Function &F, FunctionAnalysisManager &AM) {
  Module &M = *F.getParent();
  if (!M.getFunction(kRcStore) && !M.getFunction(kRcCopy)) return PreservedAnalyses::all();
  SmallVector<CallBase *, 8> dead;
  for (auto &I : instructions(F))
    if (auto *cb = dyn_cast<CallBase>(&I))
      if (rcMarkerKind(cb) != RcMarker::None && rcStackSlot(cb->getArgOperand(0))) dead.push_back(cb);
  for (auto *c : dead) c->eraseFromParent();
  if (dead.empty()) return PreservedAnalyses::all();
  PreservedAnalyses pa;
  pa.preserveSet<CFGAnalyses>();
  return pa;
}
