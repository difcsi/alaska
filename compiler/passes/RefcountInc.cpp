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
  // destination held. Before the copy, the source range is scanned and each handle
  // in it inc'd (alaska_inc_handles_in_range), then the destination's old words are
  // dec'd (__alaska_dec_handles_in_range); counting the source first keeps a handle
  // in both ranges (memmove) above zero throughout. Both ends' handles are kept
  // live past the copy, so a barrier during it finds them on the stack or in
  // registers and frees neither object under the scan or the copy.
  struct Copy {
    Instruction *inst;
    Value *dst, *src, *len;
    bool translate;  // the operands may be handles: translate them for the scans
  };
  std::vector<Copy> copiesToInstrument;

  // Masked vector stores: each written lane's words are inc'd, as a store's.
  std::vector<std::pair<Instruction *, alaska::MaskedStore>> maskedToInstrument;

  RefcountIncVisitor(llvm::Module *M) : M(M) {}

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
    if (auto m = alaska::maskedStore(&I)) {
      if (!skipSlot(m->ptr)) maskedToInstrument.push_back({&I, *m});
      return;
    }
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
    // that can carry one (see alaska::typeMayHoldHandle).
    if (!alaska::typeMayHoldHandle(valueOperand->getType())) {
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
    // refcount and prevent reclamation.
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
    if (toInstrument.empty() && copiesToInstrument.empty() && maskedToInstrument.empty()) return;

    auto &ctx = M->getContext();
    auto voidTy = Type::getVoidTy(ctx);
    auto ptrTy = PointerType::getUnqual(ctx);
    auto i64Ty = Type::getInt64Ty(ctx);

    // void alaska_inc_refcount(void *handle)
    auto incRefcountType = FunctionType::get(voidTy, {ptrTy}, false);
    auto incRefcountFunc = M->getOrInsertFunction("alaska_inc_refcount", incRefcountType);

    for (auto [storeInst, value] : toInstrument) {
      IRBuilder<> builder(storeInst);
      // Insert a call to alaska_inc_refcount before the store, one per word that can
      // be a handle.
      SmallVector<alaska::HandleWord, 4> words;
      alaska::handleWords(builder, value, M->getDataLayout(), words);
      for (auto &w : words) {
        if (w.neverHandle || alaska::valueIsNeverHandle(w.word)) continue;
        builder.CreateCall(incRefcountFunc, {w.word});
      }
    }

    for (auto &[inst, m] : maskedToInstrument) {
      IRBuilder<> builder(inst);
      Value *lanes = alaska::maskedStoreLanes(builder, m);
      Value *written = builder.CreateSelect(lanes, m.val, Constant::getNullValue(m.val->getType()));
      SmallVector<alaska::HandleWord, 8> words;
      alaska::handleWords(builder, written, M->getDataLayout(), words);
      for (auto &w : words)
        if (!w.neverHandle) builder.CreateCall(incRefcountFunc, {w.word});
    }

    if (!copiesToInstrument.empty()) {
      // void alaska_inc_handles_in_range(void *src, size_t bytes)
      auto incRangeType = FunctionType::get(voidTy, {ptrTy, i64Ty}, false);
      auto incRangeFunc = M->getOrInsertFunction("alaska_inc_handles_in_range", incRangeType);
      Function *decRangeFunc = getDecRange();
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
        builder.CreateCall(incRangeFunc, {src, len});
        builder.CreateCall(decRangeFunc, {dst, len});
        // Keep both ends' handles live past the copy.
        builder.SetInsertPoint(c.inst->getNextNode());
        for (Value *end : {c.dst, c.src}) {
          Value *h = handleOf(end);
          if (isa<Instruction>(h) || isa<Argument>(h)) builder.CreateCall(keep, {h});
        }
      }
    }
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

  // void __alaska_dec_handles_in_range(void *dst, size_t bytes): dec each word of
  // [dst, dst + bytes) as alaska_inc_handles_in_range incs them (alaska_dec_refcount
  // ignores what is not a live handle). Defined here, internal to the module: the
  // runtime has no such entry point. The __alaska name keeps the barrier passes out
  // of it and leaves it out of line; its alaska_dec_refcount calls inline.
  Function *getDecRange() {
    if (auto *f = M->getFunction("__alaska_dec_handles_in_range")) return f;
    auto &ctx = M->getContext();
    auto ptrTy = PointerType::getUnqual(ctx);
    auto i64Ty = Type::getInt64Ty(ctx);
    auto voidTy = Type::getVoidTy(ctx);
    auto *f = Function::Create(FunctionType::get(voidTy, {ptrTy, i64Ty}, false),
                               GlobalValue::InternalLinkage, "__alaska_dec_handles_in_range", M);
    auto decRefcountFunc =
        M->getOrInsertFunction("alaska_dec_refcount", FunctionType::get(voidTy, {ptrTy}, false));
    auto *entry = BasicBlock::Create(ctx, "entry", f);
    auto *loop = BasicBlock::Create(ctx, "loop", f);
    auto *exit = BasicBlock::Create(ctx, "exit", f);
    IRBuilder<> b(entry);
    Value *base = f->getArg(0);
    Value *words = b.CreateLShr(f->getArg(1), 3);
    b.CreateCondBr(b.CreateICmpEQ(words, b.getInt64(0)), exit, loop);
    b.SetInsertPoint(loop);
    auto *i = b.CreatePHI(i64Ty, 2);
    i->addIncoming(b.getInt64(0), entry);
    Value *slot = b.CreateGEP(ptrTy, base, i);
    b.CreateCall(decRefcountFunc, {b.CreateAlignedLoad(ptrTy, slot, Align(1))});
    Value *next = b.CreateAdd(i, b.getInt64(1));
    i->addIncoming(next, loop);
    b.CreateCondBr(b.CreateICmpULT(next, words), loop, exit);
    b.SetInsertPoint(exit);
    b.CreateRetVoid();
    return f;
  }
};

llvm::PreservedAnalyses RefcountIncPass::run(llvm::Module &M, llvm::ModuleAnalysisManager &AM) {
  for (auto &F : M) {
    if (F.empty()) continue;
    
    // Skip Alaska runtime functions
    if (alaska::isRuntimeFunction(F)) continue;
    // A copy function's calls are counted where they are made (visitCallInst); its
    // own stores would count the copy again.
    if (alaska::copyCallArgs(F.getName())) continue;

    RefcountIncVisitor visitor(&M);
    visitor.visit(F);
    visitor.instrument();
  }

  return PreservedAnalyses::none();
}
