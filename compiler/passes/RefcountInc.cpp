#include <alaska/Passes.h>
#include <alaska/RefcountElision.h>
#include <alaska/RefcountMarkers.h>
#include <alaska/Translations.h>
#include <alaska/Utils.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Metadata.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/IR/Statepoint.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>

using namespace llvm;
using alaska::underlyingThroughTranslate;

// Tier 1: true if `v` provably cannot be a live heap handle at runtime, so
// alaska_inc_refcount(v) is a guaranteed no-op (from_handle_safe -> nullptr; see
// runtime/core/translate.cpp) and the increment barrier can be elided. Handles
// originate only from halloc/hcalloc and always have the top (sign) bit set; globals,
// stack addresses, null, and non-negative integer constants all have it clear. There is
// no dec-side concern: the decrement barrier acts on the slot's *old* value, not on this
// one. Conservative -- anything that could carry a handle (a load, phi, select, argument,
// or any call result other than a recognized address derivation) returns false.
static bool incValueIsNeverHandle(Value *v) {
  Value *u = underlyingThroughTranslate(v);  // strips casts / const GEPs / translate.
  if (isa<ConstantPointerNull>(u)) return true;
  if (isa<GlobalValue>(u)) return true;  // global variable / function address.
  if (isa<AllocaInst>(u)) return true;   // stack address.
  // inttoptr of a provably non-negative constant: top (handle) bit clear.
  u = u->stripPointerCasts();
  if (auto *i2p = dyn_cast<IntToPtrInst>(u)) {
    if (auto *ci = dyn_cast<ConstantInt>(i2p->getOperand(0))) return !ci->isNegative();
    return false;
  }
  if (auto *ce = dyn_cast<ConstantExpr>(u)) {
    if (ce->getOpcode() == Instruction::IntToPtr) {
      if (auto *ci = dyn_cast<ConstantInt>(ce->getOperand(0))) return !ci->isNegative();
    }
  }
  return false;
}

/**
 * RefcountIncPass - Lowers the refcount markers alaska-refcount-mark put in before
 * the optimizer (alaska/RefcountMarkers.h): a store or field marker's increment of
 * the value stored (RefcountDec then lowers its decrement), and a copy marker's
 * scans. It counts nothing the markers do not name: every store and copy of the
 * program was marked before -O3, and those -O3 made are copies of them.
 */

class RefcountIncLowering {
 public:
  llvm::Module *M;
  RefcountIncLowering(llvm::Module *M) : M(M) {}

  // A call into a defined function needs a location where the caller has debug
  // info; a statepoint, or a call the vectoriser made, may have none.
  static void locate(IRBuilder<> &b, Instruction *at) {
    if (at->getDebugLoc()) return;
    if (auto *sp = at->getFunction()->getSubprogram())
      b.SetCurrentDebugLocation(DILocation::get(at->getContext(), 0, 0, sp));
  }

  // A vector marker: a scalar one per lane, an off lane storing null over null.
  void scalarise(CallInst *c, bool masked) {
    if (!alaska::rcStackSlot(c->getArgOperand(0))) {
      IRBuilder<> b(c);
      auto *null = ConstantPointerNull::get(PointerType::getUnqual(M->getContext()));
      auto n = cast<FixedVectorType>(c->getArgOperand(0)->getType())->getNumElements();
      for (unsigned i = 0; i < n; i++) {
        Value *slot = b.CreateExtractElement(c->getArgOperand(0), i);
        Value *old = b.CreateExtractElement(c->getArgOperand(1), i);
        Value *nw = b.CreateExtractElement(c->getArgOperand(2), i);
        if (masked) {
          Value *on = b.CreateExtractElement(c->getArgOperand(3), i);
          old = b.CreateSelect(on, old, null);
          nw = b.CreateSelect(on, nw, null);
        }
        b.CreateCall(alaska::rcStoreMarker(*M), {slot, old, nw});
      }
    }
    c->eraseFromParent();
  }

  // A store marker: inc the value stored. Dropped whole when its slot is a stack
  // slot or sret temporary (a root, kept by the conservative stack scan, never
  // counted; the matching dec-on-free only runs on heap objects), when the value is
  // the one it overwrites (*p = *p: the inc and the dec cancel), and when the value
  // is undefined (the optimizer drops a store of undef: the slot keeps its old
  // value, and its count).
  void lowerStore(CallInst *c) {
    Value *slot = c->getArgOperand(0), *old = c->getArgOperand(1), *nw = c->getArgOperand(2);
    if (alaska::rcStackSlot(slot) || isa<UndefValue>(nw) ||
        old->stripPointerCasts() == nw->stripPointerCasts()) {
      c->eraseFromParent();
      return;
    }
    // Tier 1: the value stored provably is not a live handle, so the inc would no-op
    // at runtime. (The dec acts on the old value, which may well be one.)
    if (incValueIsNeverHandle(nw)) return;
    IRBuilder<> b(c);
    locate(b, c);
    auto incType = FunctionType::get(b.getVoidTy(), {b.getPtrTy()}, false);
    b.CreateCall(M->getOrInsertFunction("alaska_inc_refcount", incType), {nw});
  }

  // A field marker: inc the pointer a struct copy put in the slot, read back from
  // it (RefcountDec decs the old one).
  void lowerField(CallInst *c) {
    Value *slot = c->getArgOperand(0);
    if (alaska::rcStackSlot(slot)) {
      c->eraseFromParent();
      return;
    }
    IRBuilder<> b(c);
    locate(b, c);
    auto ptrTy = b.getPtrTy();
    auto translate = M->getOrInsertFunction("alaska_translate", FunctionType::get(ptrTy, {ptrTy}, false));
    Value *nw = b.CreateAlignedLoad(ptrTy, b.CreateCall(translate, {slot}), Align(1), "rc.new");
    auto incType = FunctionType::get(b.getVoidTy(), {ptrTy}, false);
    b.CreateCall(M->getOrInsertFunction("alaska_inc_refcount", incType), {nw});
  }

  // The copy a copy marker was put before, if -O3 left it whole: the next copy in
  // the block onto the same place, from the same place, of as many bytes.
  // (llvm.memcpy's operands are translated by now; a libc call's, wrapped in a
  // statepoint, are not.)
  struct Copy {
    Instruction *inst = nullptr;
    Value *dst, *src, *len;
    bool translate;
  };
  Copy followingCopy(CallInst *c) {
    auto &DL = M->getDataLayout();
    auto same = [&](Value *a, Value *b) {
      APInt oa(DL.getIndexTypeSizeInBits(a->getType()), 0), ob(DL.getIndexTypeSizeInBits(b->getType()), 0);
      return alaska::baseAndConstOffset(a, DL, oa) == alaska::baseAndConstOffset(b, DL, ob) && oa == ob;
    };
    for (Instruction *I = c->getNextNode(); I; I = I->getNextNode()) {
      Copy k;
      if (auto *mt = dyn_cast<MemTransferInst>(I)) {
        k = {I, mt->getRawDest(), mt->getRawSource(), mt->getLength(), false};
      } else if (auto *call = dyn_cast<CallBase>(I)) {
        Function *callee = call->getCalledFunction();
        SmallVector<Value *, 4> args(call->args());
        if (auto *sp = dyn_cast<GCStatepointInst>(call)) {
          callee = sp->getActualCalledFunction();
          args.assign(sp->actual_arg_begin(), sp->actual_arg_end());
        }
        auto a = callee ? alaska::copyCallArgs(callee->getName()) : std::nullopt;
        if (!a || args.size() <= std::max({a->dst, a->src, a->len})) continue;
        k = {I, args[a->dst], args[a->src], args[a->len], true};
      } else {
        continue;
      }
      if (same(k.dst, c->getArgOperand(0)) && same(k.src, c->getArgOperand(1)) &&
          k.len->getType()->isIntegerTy())
        return k;
    }
    return Copy{};
  }

  // A byte copy onto heap memory deposits new heap references that no store barrier
  // sees, and drops the ones the destination held. Before the copy, each handle
  // about to land on the destination is inc'd (__alaska_inc_copied_handles), then
  // the destination's old words are dec'd (__alaska_dec_handles_in_range); counting
  // the source first keeps a handle in both ranges (memmove) above zero throughout.
  // Both scans walk the destination's 8-byte grid, the words dec-on-free sees,
  // wherever the copy starts (a copy from offset 4 moves the handle at offset 8).
  // Both ends' handles are kept live past the copy, to its copied marker, so a
  // barrier during it finds them on the stack or in registers and frees neither
  // object under the scan or the copy.
  void lowerCopy(CallInst *c) {
    auto &ctx = M->getContext();
    auto ptrTy = PointerType::getUnqual(ctx);
    auto i64Ty = Type::getInt64Ty(ctx);
    if (alaska::rcStackSlot(c->getArgOperand(0))) {
      c->eraseFromParent();
      return;
    }
    // Counted just before the copy, if it is still there (its operands, translated
    // since, may not reach the marker; -O3 kept the copy's ends' memory as it was
    // at the marker), else at the marker.
    Copy k = followingCopy(c);
    if (!k.inst) k = {nullptr, c->getArgOperand(0), c->getArgOperand(1), c->getArgOperand(2), true};
    Instruction *at = k.inst ? k.inst : c;
    IRBuilder<> b(at);
    locate(b, at);
    Value *len = k.len;
    if (len->getType() != i64Ty) len = b.CreateZExtOrTrunc(len, i64Ty);
    Value *src = k.src, *dst = k.dst;
    if (k.translate) {
      // A raw pointer translates to itself.
      auto translate = M->getOrInsertFunction("alaska_translate", FunctionType::get(ptrTy, {ptrTy}, false));
      src = b.CreateCall(translate, {src});
      dst = b.CreateCall(translate, {dst});
    }
    b.CreateCall(getGridScan(/*inc=*/true), {dst, src, len});
    b.CreateCall(getGridScan(/*inc=*/false), {dst, dst, len});
    // Keep both ends' handles live past the copy: to the copied marker, else to just
    // after the copy or the scans.
    auto keepType = FunctionType::get(Type::getVoidTy(ctx), {ptrTy}, false);
    auto keep = InlineAsm::get(keepType, "", "r", /*hasSideEffects=*/true);
    Instruction *past = k.inst ? k.inst->getNextNode() : c->getNextNode();
    for (Instruction *I = c->getNextNode(); I; I = I->getNextNode())
      if (auto *m = dyn_cast<CallInst>(I))
        if (alaska::rcMarkerKind(m) == alaska::RcMarker::Copied && m->getArgOperand(0) == c->getArgOperand(0) &&
            m->getArgOperand(1) == c->getArgOperand(1)) {
          past = m;
          break;
        }
    b.SetInsertPoint(past);
    for (Value *end : {k.dst, k.src}) {
      Value *h = handleOf(end);
      if (isa<Instruction>(h) || isa<Argument>(h)) b.CreateCall(keep, {h});
    }
    c->eraseFromParent();
  }

  void lower(Function &F) {
    std::vector<std::pair<CallInst *, alaska::RcMarker>> markers;
    for (auto &I : instructions(F))
      if (auto *c = dyn_cast<CallInst>(&I))
        if (auto kind = alaska::rcMarkerKind(c); kind != alaska::RcMarker::None) markers.push_back({c, kind});
    for (auto [c, kind] : markers) {
      if (kind == alaska::RcMarker::VectorStore || kind == alaska::RcMarker::MaskedStore)
        scalarise(c, kind == alaska::RcMarker::MaskedStore);
      else if (kind == alaska::RcMarker::Copy)
        lowerCopy(c);
      else if (kind == alaska::RcMarker::Field)
        lowerField(c);
    }
    for (auto [c, kind] : markers)
      if (kind == alaska::RcMarker::Copied) c->eraseFromParent();
    std::vector<CallInst *> stores;
    for (auto &I : instructions(F))
      if (auto *c = dyn_cast<CallInst>(&I))
        if (alaska::rcMarkerKind(c) == alaska::RcMarker::Store) stores.push_back(c);
    for (auto *c : stores) lowerStore(c);
  }

  // The handle a (translated) copy operand points into: the alaska_translate under
  // its GEPs and casts, else the operand itself.
  static Value *handleOf(Value *p) {
    Value *u = p;
    while (true) {
      u = u->stripPointerCasts();
      if (auto *gep = dyn_cast<GEPOperator>(u)) {
        u = gep->getPointerOperand();
        continue;
      }
      break;
    }
    if (auto *call = dyn_cast<CallInst>(u))
      if (alaska::isAlaskaTranslate(call)) return call->getArgOperand(0);
    return p;
  }

  // The copy scans, defined here, internal to the module (the runtime has none that
  // takes the destination's grid). Both walk the 8-byte-aligned words of [dst, dst +
  // bytes), those dec-on-free sees:
  //   void __alaska_inc_copied_handles(void *dst, void *src, size_t bytes)
  //     incs the source word that will land on each (alaska_inc_refcount);
  //   void __alaska_dec_handles_in_range(void *dst, void *dst_again, size_t bytes)
  //     decs each (alaska_dec_refcount).
  // Both ignore what is not a live handle. A source misaligned against the
  // destination puts its handles off the grid, where dec-on-free does not see them
  // either. They hold no store and no copy, so the barrier passes, which visit them,
  // add nothing to them.
  Function *getGridScan(bool inc) {
    const char *name = inc ? "__alaska_inc_copied_handles" : "__alaska_dec_handles_in_range";
    if (auto *f = M->getFunction(name)) return f;
    auto &ctx = M->getContext();
    auto ptrTy = PointerType::getUnqual(ctx);
    auto i64Ty = Type::getInt64Ty(ctx);
    auto voidTy = Type::getVoidTy(ctx);
    auto *f = Function::Create(FunctionType::get(voidTy, {ptrTy, ptrTy, i64Ty}, false),
                               GlobalValue::InternalLinkage, name, M);
    auto barrier = M->getOrInsertFunction(inc ? "alaska_inc_refcount" : "alaska_dec_refcount",
                                          FunctionType::get(voidTy, {ptrTy}, false));
    auto *entry = BasicBlock::Create(ctx, "entry", f);
    auto *loop = BasicBlock::Create(ctx, "loop", f);
    auto *exit = BasicBlock::Create(ctx, "exit", f);
    IRBuilder<> b(entry);
    Value *dst = b.CreatePtrToInt(f->getArg(0), i64Ty);
    Value *first = b.CreateAnd(b.CreateAdd(dst, b.getInt64(7)), b.getInt64(~7ULL));
    Value *last = b.CreateAnd(b.CreateAdd(dst, f->getArg(2)), b.getInt64(~7ULL));
    // The source word landing on `first`: src + (first - dst).
    Value *base = b.CreateGEP(b.getInt8Ty(), f->getArg(1), b.CreateSub(first, dst));
    b.CreateCondBr(b.CreateICmpULT(first, last), loop, exit);
    b.SetInsertPoint(loop);
    auto *i = b.CreatePHI(i64Ty, 2);
    i->addIncoming(b.getInt64(0), entry);
    Value *slot = b.CreateGEP(ptrTy, base, i);
    b.CreateCall(barrier, {b.CreateAlignedLoad(ptrTy, slot, Align(1))});
    Value *next = b.CreateAdd(i, b.getInt64(1));
    i->addIncoming(next, loop);
    Value *at = b.CreateAdd(first, b.CreateShl(next, 3));
    b.CreateCondBr(b.CreateICmpULT(at, last), loop, exit);
    b.SetInsertPoint(exit);
    b.CreateRetVoid();
    return f;
  }
};

llvm::PreservedAnalyses RefcountIncPass::run(llvm::Module &M, llvm::ModuleAnalysisManager &AM) {
  RefcountIncLowering lowering(&M);
  for (auto &F : M)
    if (!F.empty()) lowering.lower(F);

  // The vector forms are all called no more; they were kept for the vectoriser.
  removeFromUsedLists(M, [](Constant *c) {
    auto *f = dyn_cast<Function>(c);
    return f && (f->getName().startswith(alaska::kRcStoreVector) || f->getName().startswith(alaska::kRcStoreMasked));
  });
  for (auto &F : make_early_inc_range(M)) {
    if (!F.getName().startswith(alaska::kRcStoreVector) && !F.getName().startswith(alaska::kRcStoreMasked))
      continue;
    F.removeDeadConstantUsers();
    if (F.use_empty()) F.eraseFromParent();
  }
  for (auto *name : {alaska::kRcCopy, alaska::kRcCopied})
    if (auto *f = M.getFunction(name))
      if (f->use_empty()) f->eraseFromParent();

  return PreservedAnalyses::none();
}
