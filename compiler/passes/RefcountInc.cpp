#include <alaska/Passes.h>
#include <alaska/RefcountElision.h>
#include <alaska/Translations.h>
#include <alaska/Utils.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/InstVisitor.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Metadata.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/IR/Statepoint.h>

using namespace llvm;
using alaska::underlyingThroughTranslate;

/**
 * RefcountIncPass - Inserts calls to increment the refcount when a handle
 * is written to memory. This ensures that handles that are stored maintain
 * proper reference counts for lifetime tracking.
 */

class RefcountIncVisitor : public llvm::InstVisitor<RefcountIncVisitor> {
 public:
  llvm::Module *M;
  std::vector<std::pair<StoreInst *, Value *>> toInstrument;
  // Byte copies to instrument. A memcpy/memmove of handle-containing memory deposits
  // new heap references that the store barrier never sees, and drops the ones the
  // destination held. Before the copy, each handle about to land on the destination
  // is inc'd (__alaska_inc_copied_handles), then the destination's old words are
  // dec'd (__alaska_dec_handles_in_range); counting the source first keeps a handle
  // in both ranges (memmove) above zero throughout. Both scans walk the destination's
  // 8-byte grid, the words dec-on-free sees, wherever the copy starts (a copy from
  // offset 4 moves the handle at offset 8). Both ends' handles are kept
  // live past the copy, so a barrier during it finds them on the stack or in
  // registers and frees neither object under the scan or the copy. Under the typed
  // free the dec is the runtime's alaska_typed_dec_handles_in_range(dst, bytes): only
  // the old words the destination object's type marks; the inc stays as it is. The
  // module's __alaska_typed_dec_handles_in_range calls it only if a destination word
  // passes the handle prefilter.
  struct Copy {
    Instruction *inst;
    Value *dst, *src, *len;
    bool translate;  // the operands may be handles: translate them for the scans
  };
  std::vector<Copy> copiesToInstrument;
  // Calls returning through an sret slot that is not a stack slot. The callee does
  // not count its stores there (visitStoreInst), but C++17 passes the object under
  // construction as the slot (`new T(f())`, a member or global initialized with
  // f()): after the call, the caller counts the handles the callee left in it, as
  // it would count its own stores there. The slot was raw storage: nothing to dec.
  struct Sret {
    CallBase *call;
    Value *dst;
    uint64_t bytes;
  };
  std::vector<Sret> sretsToInstrument;

  // Masked vector stores: each written lane's words are inc'd, as a store's (either
  // barrier kind).
  std::vector<std::pair<Instruction *, alaska::MaskedStore>> maskedToInstrument;

  RefcountIncVisitor(llvm::Module *M) : M(M) {}

  // PinTracking has replaced sret on a statepoint's arguments with the slot's size.
  void recordSret(CallBase &I) {
    unsigned first = 0, n = I.arg_size();
    if (auto *sp = dyn_cast<GCStatepointInst>(&I)) {
      first = GCStatepointInst::CallArgsBeginPos;
      n = sp->actual_arg_size();
    }
    for (unsigned i = first; i < first + n; i++) {
      uint64_t bytes = 0;
      if (Type *t = I.getParamStructRetType(i))
        bytes = M->getDataLayout().getTypeAllocSize(t);
      else if (I.getParamAttr(i, alaska::kSretBytesAttr).isValid())
        I.getParamAttr(i, alaska::kSretBytesAttr).getValueAsString().getAsInteger(10, bytes);
      if (bytes == 0) continue;
      // The same stack slots and kept-raw regions the store barriers skip; our own sret
      // slot is counted by our caller.
      if (skipSlot(I.getArgOperand(i))) continue;
      sretsToInstrument.push_back({&I, I.getArgOperand(i), bytes});
    }
  }

  void visitInvokeInst(llvm::InvokeInst &I) { recordSret(I); }

  // A stack slot, an sret temporary or a kept-raw region takes no barrier (see
  // visitStoreInst).
  static bool skipSlot(Value *ptr) {
    auto *underlying = underlyingThroughTranslate(ptr);
    if (isa<AllocaInst>(underlying)) return true;
    if (auto *arg = dyn_cast<Argument>(underlying))
      if (arg->hasStructRetAttr()) return true;
    return alaska::mayBeKeptRaw(ptr);
  }

  // Record a byte copy for instrumentation unless its destination is a stack
  // slot / sret temporary -- mirroring the heap-only rule for stores, since the
  // matching dec only ever runs on heap objects (alaska_hfree_dec_children).
  void recordCopy(Instruction &I, Value *dest, Value *src, Value *len, bool translate = false) {
    auto *underlying = underlyingThroughTranslate(dest);
    if (isa<AllocaInst>(underlying)) return;
    if (auto *arg = dyn_cast<Argument>(underlying)) {
      if (arg->hasStructRetAttr()) return;
    }
    if (alaska::mayBeKeptRaw(dest)) return;
    copiesToInstrument.push_back({&I, dest, src, len, translate});
  }

  // llvm.memcpy / llvm.memmove intrinsics (what clang emits for most struct and
  // container copies).
  void visitMemTransferInst(llvm::MemTransferInst &I) {
    recordCopy(I, I.getRawDest(), I.getRawSource(), I.getLength());
  }

  // Calls to the libc copy functions (alaska::copyCallArgs). PinTracking has
  // already wrapped every call in a gc.statepoint, so the callee and the arguments
  // are the statepoint's. The stub's memcpy, or the program's own, is defined in the
  // module and takes handles: the operands are translated for the scans (a raw
  // pointer translates to itself).
  void visitCallInst(llvm::CallInst &I) {
    // Masked vector stores are intrinsics, which PinTracking never wraps in a statepoint.
    if (auto m = alaska::maskedStore(&I)) {
      if (!skipSlot(m->ptr)) maskedToInstrument.push_back({&I, *m});
      return;
    }
    recordSret(I);
    Function *callee = I.getCalledFunction();
    SmallVector<Value *, 4> args(I.args());
    if (auto *sp = dyn_cast<GCStatepointInst>(&I)) {
      callee = sp->getActualCalledFunction();
      args.assign(sp->actual_arg_begin(), sp->actual_arg_end());
    }
    if (callee == nullptr) return;
    auto a = alaska::copyCallArgs(callee->getName());
    if (!a || args.size() <= std::max({a->dst, a->src, a->len})) return;
    // A program may declare its own `memcpy` with other types (gcc's builtins-69.c).
    if (!args[a->dst]->getType()->isPointerTy() || !args[a->src]->getType()->isPointerTy() ||
        !args[a->len]->getType()->isIntegerTy())
      return;
    recordCopy(I, args[a->dst], args[a->src], args[a->len], /*translate=*/true);
  }

  void visitStoreInst(llvm::StoreInst &I) {
    auto valueOperand = I.getValueOperand();
    auto pointerOperand = I.getPointerOperand();

    // Check if we're storing a potential handle: a pointer, or an integer or vector
    // that can carry one (see alaska::storeBarrier: both kinds of barrier increment).
    if (!alaska::storeMayHoldHandle(&I, valueOperand->getType())) {
      return;
    }

    // Check if the pointer operand is also a pointer (handle to handle store)
    if (!pointerOperand->getType()->isPointerTy()) {
     // return;
    }

    // Only instrument stores into *heap* memory, mirroring RefcountDec: a handle
    // stored into a stack slot is a new root, kept alive by the conservative stack
    // scan (runtime/rt/barrier.cpp), not by a heap refcount. Were we to inc here
    // while RefcountDec (correctly) skips the matching stack store, the handle's
    // refcount would ratchet up with no balancing dec and never be reclaimed.
    // underlyingThroughTranslate sees through alaska_translate() (and
    // GEPs/bitcasts) and subsumes the old localPinSet special-case.
    auto *underlying = underlyingThroughTranslate(pointerOperand);
    if (isa<AllocaInst>(underlying)) {
      return;
    }
    // A region keep-raw left on libc takes no handles (see alaska::mayBeKeptRaw).
    if (alaska::mayBeKeptRaw(pointerOperand)) {
      return;
    }
    // An sret return slot is a caller-stack temporary (see RefcountDec for the
    // full rationale). Skip it here too, so inc/dec stay balanced: RefcountDec
    // skips the matching store, and an inc with no balancing dec would leak the
    // refcount and prevent reclamation. A caller that passes heap memory as the
    // slot counts what it holds after the call (recordSret).
    if (auto *arg = dyn_cast<Argument>(underlying)) {
      if (arg->hasStructRetAttr()) {
        return;
      }
    }

    // Tier 1: the value being stored provably is not a live handle, so the inc would
    // no-op at runtime. Elide it. (The matching dec is independent -- it acts on the
    // old value at the slot, which may well be a real handle -- so we leave it alone.)
    // (Integer words are judged one by one at instrumentation.)
    if (valueOperand->getType()->isPointerTy() && alaska::valueIsNeverHandle(valueOperand)) {
      return;
    }

    // Tier 2: a redundant self-copy (*P = *P) -- inc(new) and dec(old==new) cancel.
    // Elide the inc here and tag the store so RefcountDec elides the matching dec
    // (see alaska/RefcountElision.h). RefcountInc is the sole decider/writer of the tag.
    if (alaska::storeIsRedundantSelfCopy(&I, M->getDataLayout())) {
      I.setMetadata(alaska::kRefcountElidedMD, MDNode::get(M->getContext(), {}));
      return;
    }

    // Mark this store for instrumentation
    toInstrument.push_back({&I, valueOperand});
  }

  void instrument() {
    if (toInstrument.empty() && copiesToInstrument.empty() && sretsToInstrument.empty() &&
        maskedToInstrument.empty()) return;

    auto &ctx = M->getContext();
    auto voidTy = Type::getVoidTy(ctx);
    auto ptrTy = PointerType::getUnqual(ctx);
    auto i64Ty = Type::getInt64Ty(ctx);

    // void alaska_inc_refcount_slot(void *handle, void *slot): skips a slot on the thread's
    // stack, as RefcountDec's barrier does.
    auto incRefcountType = FunctionType::get(voidTy, {ptrTy, ptrTy}, false);
    auto incRefcountFunc = M->getOrInsertFunction("alaska_inc_refcount_slot", incRefcountType);

    // Insert a call to alaska_inc_refcount_slot before the store, one per word that can be
    // a handle.
    for (auto [storeInst, value] : toInstrument)
      incWords(storeInst, value, incRefcountFunc, storeInst->getPointerOperand());

    for (auto &[inst, m] : maskedToInstrument) {
      IRBuilder<> builder(inst);
      Value *lanes = alaska::maskedStoreLanes(builder, m);
      Value *written = builder.CreateSelect(lanes, m.val, Constant::getNullValue(m.val->getType()));
      incWords(inst, written, incRefcountFunc, m.ptr);
    }

    if (!copiesToInstrument.empty()) {
      Function *incRangeFunc = getGridScan(/*inc=*/true);
#if ALASKA_REFCOUNT_FREE_TYPED
      Function *typedDecFunc = getTypedDecScan();
#else
      Function *decRangeFunc = getGridScan(/*inc=*/false);
#endif
      auto keepType = FunctionType::get(voidTy, {ptrTy}, false);
      auto keep = InlineAsm::get(keepType, "", "r", /*hasSideEffects=*/true);

      for (auto &c : copiesToInstrument) {
        IRBuilder<> builder(c.inst);
        // A call into a defined function needs a location where the caller has debug
        // info; a statepoint may have none.
        if (!c.inst->getDebugLoc())
          if (auto *sp = c.inst->getFunction()->getSubprogram())
            builder.SetCurrentDebugLocation(DILocation::get(M->getContext(), 0, 0, sp));
        Value *len = c.len;
        if (len->getType() != i64Ty) len = builder.CreateZExtOrTrunc(len, i64Ty);
        Value *src = c.src, *dst = c.dst;
        if (c.translate) {
          auto translate =
              M->getOrInsertFunction("alaska_translate", FunctionType::get(ptrTy, {ptrTy}, false));
          src = builder.CreateCall(translate, {src});
          dst = builder.CreateCall(translate, {dst});
        }
        builder.CreateCall(incRangeFunc, {dst, src, len});
#if ALASKA_REFCOUNT_FREE_TYPED
        builder.CreateCall(typedDecFunc, {dst, len});
#else
        builder.CreateCall(decRangeFunc, {dst, dst, len});
#endif
        // Keep both ends' handles live past the copy.
        builder.SetInsertPoint(c.inst->getNextNode());
        for (Value *end : {c.dst, c.src}) {
          Value *h = handleOf(end);
          if (isa<Instruction>(h) || isa<Argument>(h)) builder.CreateCall(keep, {h});
        }
      }
    }

    if (!sretsToInstrument.empty()) {
      Function *incRangeFunc = getGridScan(/*inc=*/true);
      auto translate =
          M->getOrInsertFunction("alaska_translate", FunctionType::get(ptrTy, {ptrTy}, false));
      auto keep = InlineAsm::get(FunctionType::get(voidTy, {ptrTy}, false), "", "r", true);
      for (auto &s : sretsToInstrument) {
        Instruction *at = s.call->getNextNode();
        if (auto *inv = dyn_cast<InvokeInst>(s.call)) {
          BasicBlock *dest = inv->getNormalDest();
          if (!dest->getSinglePredecessor()) dest = SplitEdge(inv->getParent(), dest);
          at = &*dest->getFirstInsertionPt();
        }
        IRBuilder<> builder(at);
        builder.SetCurrentDebugLocation(s.call->getDebugLoc());
        if (!s.call->getDebugLoc())
          if (auto *sp = s.call->getFunction()->getSubprogram())
            builder.SetCurrentDebugLocation(DILocation::get(M->getContext(), 0, 0, sp));
        // The callee may have moved the object: translate it now.
        Value *dst = builder.CreateCall(translate, {s.dst});
        builder.CreateCall(incRangeFunc, {dst, dst, builder.getInt64(s.bytes)});
        // Keep the object's handle live past the scan.
        Value *h = handleOf(s.dst);
        if (isa<Instruction>(h) || isa<Argument>(h)) builder.CreateCall(keep, {h});
      }
    }
  }

  // Increment the words of `v` that can be handles, stored into `slot`, before `at`. An
  // integer vector of two or more such words tests them once, its lanes against the
  // handle prefilter, and increments them (the runtime tests each again) only if one may
  // be a handle: a copy of integer data takes a compare and a branch, not a call per word.
  void incWords(Instruction *at, Value *v, FunctionCallee inc, Value *slot) {
    auto &DL = M->getDataLayout();
    IRBuilder<> b(at);
    auto *vt = dyn_cast<FixedVectorType>(v->getType());
    unsigned bits = vt && vt->getElementType()->isIntegerTy() ? DL.getTypeSizeInBits(vt) : 0;
    if (bits >= 128 && bits % 64 == 0) {
      auto *wt = FixedVectorType::get(b.getInt64Ty(), bits / 64);
      v = b.CreateBitCast(v, wt);
      unsigned live = 0;
      for (unsigned k = 0; k < bits / 64; k++) live += !alaska::laneFailsHandlePrefilter(v, k, DL);
      if (live >= 2) {
        Value *masked = b.CreateAnd(v, ConstantInt::get(wt, alaska::handlePrefilterMask()));
        Value *any = b.CreateOrReduce(b.CreateICmpEQ(masked, ConstantInt::get(wt, 1ULL << 63)));
        DebugLoc loc = b.getCurrentDebugLocation();
        b.SetInsertPoint(SplitBlockAndInsertIfThen(any, at, /*Unreachable=*/false));
        b.SetCurrentDebugLocation(loc);
      }
    }
    SmallVector<Value *, 8> words;
    alaska::handleWords(b, v, words);
    for (auto *w : words)
      if (!alaska::wordFailsHandlePrefilter(w, DL)) b.CreateCall(inc, {w, slot});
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

  // The copy scans, defined here, internal to the module (under the typed free the dec is
  // the runtime's, which walks the same grid by the destination's type). Both walk the
  // 8-byte-aligned words of [dst, dst + bytes), those dec-on-free sees:
  //   void __alaska_inc_copied_handles(void *dst, void *src, size_t bytes)
  //     incs the source word that will land on each (alaska_inc_refcount_slot);
  //   void __alaska_dec_handles_in_range(void *dst, void *dst_again, size_t bytes)
  //     decs each (alaska_dec_refcount_slot).
  // Both ignore what is not a live handle, and a destination on the thread's stack. A
  // source misaligned against the destination puts its handles off the grid, where
  // dec-on-free does not see them either. They hold no store and no copy, so the
  // barrier passes, which visit them, add nothing to them.
  Function *getGridScan(bool inc) {
    const char *name = inc ? "__alaska_inc_copied_handles" : "__alaska_dec_handles_in_range";
    if (auto *f = M->getFunction(name)) return f;
    auto &ctx = M->getContext();
    auto ptrTy = PointerType::getUnqual(ctx);
    auto i64Ty = Type::getInt64Ty(ctx);
    auto voidTy = Type::getVoidTy(ctx);
    auto *f = Function::Create(FunctionType::get(voidTy, {ptrTy, ptrTy, i64Ty}, false),
                               GlobalValue::InternalLinkage, name, M);
    auto barrier = M->getOrInsertFunction(inc ? "alaska_inc_refcount_slot" : "alaska_dec_refcount_slot",
                                          FunctionType::get(voidTy, {ptrTy, ptrTy}, false));
    auto *entry = BasicBlock::Create(ctx, "entry", f);
    auto *loop = BasicBlock::Create(ctx, "loop", f);
    auto *exit = BasicBlock::Create(ctx, "exit", f);
    IRBuilder<> b(entry);
    Value *dst = b.CreatePtrToInt(f->getArg(0), i64Ty);
    Value *first = b.CreateAnd(b.CreateAdd(dst, b.getInt64(7)), b.getInt64(~7ULL));
    Value *last = b.CreateAnd(b.CreateAdd(dst, f->getArg(2)), b.getInt64(~7ULL));
    // The source word landing on `first`: src + (first - dst).
    Value *base = b.CreateGEP(b.getInt8Ty(), f->getArg(1), b.CreateSub(first, dst));
    Value *dstBase = b.CreateGEP(b.getInt8Ty(), f->getArg(0), b.CreateSub(first, dst));
    b.CreateCondBr(b.CreateICmpULT(first, last), loop, exit);
    b.SetInsertPoint(loop);
    auto *i = b.CreatePHI(i64Ty, 2);
    i->addIncoming(b.getInt64(0), entry);
    Value *slot = b.CreateGEP(ptrTy, base, i);
    b.CreateCall(barrier, {b.CreateAlignedLoad(ptrTy, slot, Align(1)), b.CreateGEP(ptrTy, dstBase, i)});
    Value *next = b.CreateAdd(i, b.getInt64(1));
    i->addIncoming(next, loop);
    Value *at = b.CreateAdd(first, b.CreateShl(next, 3));
    b.CreateCondBr(b.CreateICmpULT(at, last), loop, exit);
    b.SetInsertPoint(exit);
    b.CreateRetVoid();
    return f;
  }

#if ALASKA_REFCOUNT_FREE_TYPED
  // Under the typed free, internal to the module:
  //   void __alaska_typed_dec_handles_in_range(void *dst, size_t bytes)
  // calls the runtime's alaska_typed_dec_handles_in_range(dst, bytes) only if a word on the
  // 8-byte grid of [dst, dst + bytes) passes the handle prefilter: the runtime decrements
  // only live handles, which all pass it, so a copy over none (integer data, nulls) skips
  // the call and its object and type lookups.
  Function *getTypedDecScan() {
    const char *name = "__alaska_typed_dec_handles_in_range";
    if (auto *f = M->getFunction(name)) return f;
    auto &ctx = M->getContext();
    auto ptrTy = PointerType::getUnqual(ctx);
    auto i64Ty = Type::getInt64Ty(ctx);
    auto voidTy = Type::getVoidTy(ctx);
    auto *f = Function::Create(FunctionType::get(voidTy, {ptrTy, i64Ty}, false),
                               GlobalValue::InternalLinkage, name, M);
    auto dec = M->getOrInsertFunction("alaska_typed_dec_handles_in_range",
                                      FunctionType::get(voidTy, {ptrTy, i64Ty}, false));
    auto *entry = BasicBlock::Create(ctx, "entry", f);
    auto *loop = BasicBlock::Create(ctx, "loop", f);
    auto *next = BasicBlock::Create(ctx, "next", f);
    auto *call = BasicBlock::Create(ctx, "call", f);
    auto *exit = BasicBlock::Create(ctx, "exit", f);
    IRBuilder<> b(entry);
    Value *dst = b.CreatePtrToInt(f->getArg(0), i64Ty);
    Value *first = b.CreateAnd(b.CreateAdd(dst, b.getInt64(7)), b.getInt64(~7ULL));
    Value *last = b.CreateAnd(b.CreateAdd(dst, f->getArg(1)), b.getInt64(~7ULL));
    Value *dstBase = b.CreateGEP(b.getInt8Ty(), f->getArg(0), b.CreateSub(first, dst));
    b.CreateCondBr(b.CreateICmpULT(first, last), loop, exit);
    b.SetInsertPoint(loop);
    auto *i = b.CreatePHI(i64Ty, 2);
    i->addIncoming(b.getInt64(0), entry);
    Value *w = b.CreateAlignedLoad(i64Ty, b.CreateGEP(i64Ty, dstBase, i), Align(8));
    Value *handle = b.CreateICmpEQ(b.CreateAnd(w, b.getInt64(alaska::handlePrefilterMask())),
                                   b.getInt64(1ULL << 63));
    b.CreateCondBr(handle, call, next);
    b.SetInsertPoint(next);
    Value *n = b.CreateAdd(i, b.getInt64(1));
    i->addIncoming(n, next);
    b.CreateCondBr(b.CreateICmpULT(b.CreateAdd(first, b.CreateShl(n, 3)), last), loop, exit);
    b.SetInsertPoint(call);
    b.CreateCall(dec, {f->getArg(0), f->getArg(1)});
    b.CreateBr(exit);
    b.SetInsertPoint(exit);
    b.CreateRetVoid();
    return f;
  }
#endif
};

llvm::PreservedAnalyses RefcountIncPass::run(llvm::Module &M, llvm::ModuleAnalysisManager &AM) {
  for (auto &F : M) {
    if (F.empty()) continue;
    
    // Skip Alaska runtime functions
    auto section = F.getSection();
    if (section.starts_with("$__ALASKA__")) {
      continue;
    }
    // A copy function's calls are counted where they are made (visitCallInst); its
    // own stores would count the copy again.
    if (alaska::copyCallArgs(F.getName())) continue;

    RefcountIncVisitor visitor(&M);
    visitor.visit(F);
    visitor.instrument();
  }

  return PreservedAnalyses::none();
}
