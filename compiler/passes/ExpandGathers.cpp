#include <alaska/Passes.h>
#include <alaska/Utils.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/Analysis/VectorUtils.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>

using namespace llvm;

// Lane `k` of the vector `v`. A lane of an address computed from one base (`gep p, <N x
// i64>`) is computed again from that base, so the later passes see what it points into.
static Value *laneOf(IRBuilder<> &b, Value *v, unsigned k) {
  if (auto *e = findScalarElement(v, k)) return e;
  if (auto *gep = dyn_cast<GEPOperator>(v)) {
    auto scalar = [&](Value *o) { return o->getType()->isVectorTy() ? laneOf(b, o, k) : o; };
    SmallVector<Value *, 4> idx;
    for (Value *i : gep->indices()) idx.push_back(scalar(i));
    return b.CreateGEP(gep->getSourceElementType(), scalar(gep->getPointerOperand()), idx, "",
                       gep->isInBounds());
  }
  return b.CreateExtractElement(v, k);
}

// Can the access stay a gather or scatter? All its lanes are in one global or stack array, so
// there is nothing to translate, and it stores nothing that can be a handle: the refcount
// barriers look at each such store. Stack promotion may still make a stack array a handle.
static bool staysWhole(Value *ptrs, Type *stored) {
  if (stored && !stored->isFloatingPointTy() &&
      !(stored->isIntegerTy() && stored->getIntegerBitWidth() < 64))
    return false;
  while (ptrs && ptrs->getType()->isVectorTy()) {
    auto *gep = dyn_cast<GEPOperator>(ptrs);
    ptrs = gep ? gep->getPointerOperand() : getSplatValue(ptrs);
  }
  if (!ptrs) return false;
  auto *base = getUnderlyingObject(ptrs);
  return isa<GlobalVariable>(base) || (isa<AllocaInst>(base) && !getenv("ALASKA_STACK_PROMOTE"));
}

// Expand a gather or scatter into a load or store per lane, in lane order.
static void expand(IntrinsicInst *I) {
  Intrinsic::ID id = I->getIntrinsicID();
  bool vp = id == Intrinsic::vp_gather || id == Intrinsic::vp_scatter;
  bool store = id == Intrinsic::masked_scatter || id == Intrinsic::vp_scatter;

  // masked.gather(ptrs, align, mask, passthru), masked.scatter(value, ptrs, align, mask),
  // vp.gather(ptrs, mask, evl), vp.scatter(value, ptrs, mask, evl).
  unsigned p = store ? 1 : 0;
  Value *ptrs = I->getArgOperand(p);
  Value *mask = I->getArgOperand(vp ? p + 1 : p + 2);
  Value *evl = vp ? I->getArgOperand(p + 2) : nullptr;
  auto *vt = cast<FixedVectorType>(store ? I->getArgOperand(0)->getType() : I->getType());
  Type *t = vt->getElementType();
  Align align = vp ? I->getParamAlign(p).value_or(I->getModule()->getDataLayout().getABITypeAlign(t))
                   : cast<ConstantInt>(I->getArgOperand(p + 1))->getAlignValue();
  Value *result = nullptr;
  if (!store) result = vp ? PoisonValue::get(vt) : I->getArgOperand(3);

  for (unsigned k = 0; k < vt->getNumElements(); k++) {
    IRBuilder<> b(I);
    Value *on = laneOf(b, mask, k);
    if (evl) on = b.CreateAnd(on, b.CreateICmpUGT(evl, ConstantInt::get(evl->getType(), k)));
    auto *c = dyn_cast<ConstantInt>(on);
    if ((c && c->isZero()) || isa<UndefValue>(on)) continue;

    BasicBlock *off = I->getParent();
    if (!c) {
      b.SetInsertPoint(SplitBlockAndInsertIfThen(on, I, /*Unreachable=*/false));
      b.SetCurrentDebugLocation(I->getDebugLoc());
    }
    Value *at = laneOf(b, ptrs, k);
    Instruction *access;
    if (store) {
      access = b.CreateAlignedStore(laneOf(b, I->getArgOperand(0), k), at, align);
    } else {
      access = b.CreateAlignedLoad(t, at, align);
      Value *with = b.CreateInsertElement(result, access, k);
      if (!c) {
        IRBuilder<> join(&I->getParent()->front());
        auto *phi = join.CreatePHI(vt, 2);
        phi->addIncoming(with, b.GetInsertBlock());
        phi->addIncoming(result, off);
        with = phi;
      }
      result = with;
    }
    access->copyMetadata(*I, {LLVMContext::MD_tbaa, LLVMContext::MD_alias_scope, LLVMContext::MD_noalias});
  }

  if (result) I->replaceAllUsesWith(result);
  I->eraseFromParent();
}

PreservedAnalyses AlaskaExpandGathersPass::run(Module &M, ModuleAnalysisManager &AM) {
  SmallVector<IntrinsicInst *, 16> work;
  for (auto &F : M)
    for (auto &I : instructions(F))
      if (auto *ii = dyn_cast<IntrinsicInst>(&I)) switch (ii->getIntrinsicID()) {
          case Intrinsic::masked_gather:
          case Intrinsic::vp_gather:
            if (isa<FixedVectorType>(ii->getType()) && !staysWhole(ii->getArgOperand(0), nullptr))
              work.push_back(ii);
            break;
          case Intrinsic::masked_scatter:
          case Intrinsic::vp_scatter:
            if (auto *vt = dyn_cast<FixedVectorType>(ii->getArgOperand(0)->getType());
                vt && !staysWhole(ii->getArgOperand(1), vt->getElementType()))
              work.push_back(ii);
            break;
          default:
            break;
        }

  for (auto *ii : work) expand(ii);
  return work.empty() ? PreservedAnalyses::all() : PreservedAnalyses::none();
}
