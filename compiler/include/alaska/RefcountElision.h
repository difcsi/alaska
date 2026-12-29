#pragma once

// Shared helpers for the reference-count barrier passes (RefcountInc / RefcountDec).
// These passes run late in alaska-transform (after pointer->handle translate, GC
// statepoint insertion, and localPinSet pinning), so a store's pointer/value is
// typically wrapped in alaska_translate() and constant-offset GEPs/bitcasts.

#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Operator.h>
#include <llvm/Support/KnownBits.h>
#include <config.h>
#include <optional>

#if !defined(ALASKA_SIZE_BITS) || !defined(ALASKA_SQUEEZE_BITS)
#error "the refcount barriers' handle prefilter needs ALASKA_SIZE_BITS and ALASKA_SQUEEZE_BITS"
#endif

namespace alaska {

// The libc copy functions, by name: which arguments are the destination, the source
// and the length (bcopy takes the source first). A call to one is a byte copy, as
// llvm.memcpy / llvm.memmove are.
struct CopyCallArgs {
  unsigned dst, src, len;
};

inline std::optional<CopyCallArgs> copyCallArgs(llvm::StringRef n) {
  if (n == "memcpy" || n == "memmove" || n == "mempcpy" || n == "__memcpy_chk" ||
      n == "__memmove_chk" || n == "__mempcpy_chk")
    return CopyCallArgs{0, 1, 2};
  if (n == "bcopy") return CopyCallArgs{1, 0, 2};
  return std::nullopt;
}

// String attribute PinTracking leaves on a statepoint argument that was the call's
// sret slot (a statepoint cannot carry sret): the slot's size in bytes. RefcountInc
// counts the handles the callee left in a heap slot (see recordSret).
static constexpr const char *kSretBytesAttr = "alaska.sret";

// Can a store of type `t` put a handle into memory? A pointer, and an integer or a
// vector of integers or pointers of 64 bits or more: InstCombine copies a pointer-sized
// struct as an i64, the vectorisers copy pointers as <N x ptr> or <N x i64>. An
// aggregate holds any of these. Floating point does not carry handles.
inline bool typeMayHoldHandle(llvm::Type *t) {
  using namespace llvm;
  if (t->isPointerTy()) return true;
  if (auto *it = dyn_cast<IntegerType>(t)) return it->getBitWidth() >= 64;
  if (auto *vt = dyn_cast<FixedVectorType>(t)) {
    Type *e = vt->getElementType();
    if (e->isPointerTy()) return true;
    return e->isIntegerTy() && e->getIntegerBitWidth() * vt->getNumElements() >= 64;
  }
  if (auto *st = dyn_cast<StructType>(t)) {
    for (Type *e : st->elements())
      if (typeMayHoldHandle(e)) return true;
    return false;
  }
  if (auto *at = dyn_cast<ArrayType>(t)) return typeMayHoldHandle(at->getElementType());
  return false;
}

// What the !tbaa tag of `I` says its access is: a pointer ("any pointer" or below it,
// -fpointer-tbaa's "p1 int"), a non-pointer scalar ("long", "int"), or unknown (no tag
// at -O0 or after an optimisation dropped it, the root, or the char type every type
// may alias: unions, char access). Clang's struct-path tag is {base, access, offset},
// an old scalar tag is the access type itself; a type node is {name, parent, ...}, or
// {parent, size, name, ...} in the new format.
enum class TbaaKind { Pointer, Scalar, Unknown };

inline TbaaKind tbaaKind(const llvm::Instruction *I) {
  using namespace llvm;
  auto *tag = I->getMetadata(LLVMContext::MD_tbaa);
  if (!tag || tag->getNumOperands() < 2) return TbaaKind::Unknown;
  auto *t = isa<MDNode>(tag->getOperand(0)) ? dyn_cast<MDNode>(tag->getOperand(1)) : tag;
  auto parent = [](const MDNode *n) -> const MDNode * {
    if (n->getNumOperands() < 2) return nullptr;
    return dyn_cast<MDNode>(n->getOperand(isa<MDString>(n->getOperand(0)) ? 1 : 0));
  };
  auto name = [](const MDNode *n) -> StringRef {
    unsigned k = isa<MDString>(n->getOperand(0)) ? 0 : 2;
    auto *s = n->getNumOperands() > k ? dyn_cast<MDString>(n->getOperand(k)) : nullptr;
    return s ? s->getString() : "";
  };
  if (!t || !parent(t) || !parent(parent(t))) return TbaaKind::Unknown;  // the root, or char.
  // The new format also tags a copy of a whole struct, by the struct: a node with fields.
  if (!isa<MDString>(t->getOperand(0)) && t->getNumOperands() > 3) return TbaaKind::Unknown;
  for (const MDNode *n = t; n; n = parent(n))
    if (name(n) == "any pointer") return TbaaKind::Pointer;
  return TbaaKind::Scalar;
}

// ALASKA_REFCOUNT_INT_STORES (alaska --refcount-int-stores) counts every integer store
// that can hold a handle, whatever the store design: for programs that keep handles in
// uintptr_t or long. Unset, empty or "0" is off.
inline bool countIntStores() {
  static bool set = [] {
    llvm::StringRef s = getenv("ALASKA_REFCOUNT_INT_STORES");  // NULL is empty.
    return !s.empty() && s != "0";
  }();
  return set;
}

// The mask of the runtime's handle prefilter (Mapping::could_be_aligned_handle): a word
// `w` may be a handle iff (w & mask) == 1 << 63, its sign bit set and the bits that
// decode to a Mapping's low (alignment) bits, sizeof(Mapping) - 1 = 7, clear.
constexpr uint64_t handlePrefilterMask() {
  return (1ULL << 63) | (7ULL << (ALASKA_SIZE_BITS - ALASKA_SQUEEZE_BITS));
}

// Do the known bits `k` of a 64-bit word fail the handle prefilter?
inline bool knownBitsFailHandlePrefilter(const llvm::KnownBits &k) {
  return k.Zero[63] || !(k.One & llvm::APInt(64, handlePrefilterMask() & ~(1ULL << 63))).isZero();
}

// Does every 64-bit word of constant `c` (an integer or integer vector) fail the handle
// prefilter, so that none can be a live handle?
inline bool constantHoldsNoHandle(const llvm::Constant *c) {
  using namespace llvm;
  if (isa<UndefValue>(c) || c->isNullValue()) return true;
  APInt bits;
  if (auto *ci = dyn_cast<ConstantInt>(c)) {
    bits = ci->getValue();
  } else if (auto *vt = dyn_cast<FixedVectorType>(c->getType())) {
    unsigned w = vt->getScalarSizeInBits(), n = vt->getNumElements();
    if (!vt->getElementType()->isIntegerTy()) return false;
    bits = APInt(w * n, 0);
    for (unsigned k = 0; k < n; k++) {
      const Constant *e = c->getAggregateElement(k);
      if (e && isa<UndefValue>(e)) continue;
      auto *ei = dyn_cast_or_null<ConstantInt>(e);
      if (!ei) return false;
      bits.insertBits(ei->getValue(), k * w);
    }
  } else {
    return false;
  }
  for (unsigned k = 0; k + 64 <= bits.getBitWidth(); k += 64)
    if (!knownBitsFailHandlePrefilter(KnownBits::makeConstant(bits.extractBits(64, k))))
      return false;
  return true;
}

// Is `v` built only from integers narrower than 64 bits, loads whose !tbaa names a
// non-pointer scalar, and constants that cannot be live handles, through casts,
// arithmetic, vector and aggregate inserts and extracts, selects and phis? Then it is
// integer data, no copy of a handle: a store design's provenance rule (intStoreBarrier)
// can take an untagged store of it for one of an integer type.
inline bool builtFromNonHandles(const llvm::Value *v,
                                llvm::SmallPtrSetImpl<const llvm::Value *> &seen,
                                unsigned depth = 0) {
  using namespace llvm;
  if (auto *it = dyn_cast<IntegerType>(v->getType()))
    if (it->getBitWidth() < 64) return true;
  if (auto *c = dyn_cast<Constant>(v)) return constantHoldsNoHandle(c);
  if (v->getType()->isPtrOrPtrVectorTy() || depth > 12) return false;
  if (!seen.insert(v).second) return true;  // a phi cycle: its other inputs decide.
  auto from = [&](const Value *o) { return builtFromNonHandles(o, seen, depth + 1); };
  if (auto *ld = dyn_cast<LoadInst>(v)) return tbaaKind(ld) == TbaaKind::Scalar;
  if (isa<PtrToIntInst>(v)) return false;
  if (isa<CastInst>(v) || isa<FreezeInst>(v) || isa<ExtractElementInst>(v))
    return from(cast<User>(v)->getOperand(0));
  if (isa<BinaryOperator>(v) || isa<InsertElementInst>(v) || isa<ShuffleVectorInst>(v) ||
      isa<InsertValueInst>(v))
    return from(cast<User>(v)->getOperand(0)) && from(cast<User>(v)->getOperand(1));
  if (auto *ev = dyn_cast<ExtractValueInst>(v)) return from(ev->getAggregateOperand());
  if (auto *sel = dyn_cast<SelectInst>(v)) return from(sel->getTrueValue()) && from(sel->getFalseValue());
  if (auto *phi = dyn_cast<PHINode>(v)) return all_of(phi->incoming_values(), from);
  return false;
}

// The refcount barrier a store `I` of a value of type `t` takes:
//   None:    no word of it can be a handle.
//   IncOnly: increment the handles it stores (RefcountInc).
//   Full:    that, and decrement the handles it overwrites (RefcountDec).
// A pointer or a vector of pointers takes the full barrier. An integer, integer vector
// or aggregate that can hold a 64-bit word can copy a handle too (InstCombine copies a
// pointer-sized struct as an i64, the vectorisers pointers as <N x i64>): which barrier
// it takes is the rule of the store design the build is configured with
// (ALASKA_REFCOUNT_STORE_DESIGN), intStoreBarrier; under countIntStores the full barrier.
// The value is a store's, a masked store's first argument, or the new value of an exchange or a
// compare-and-swap. An atomic one takes the full barrier in every design if it may be of a
// pointer (atomicMayHoldPointer).
enum class StoreBarrier { None, IncOnly, Full };

// The value a store, masked store, exchange or compare-and-swap `I` writes.
inline const llvm::Value *storedValue(const llvm::Instruction *I) {
  using namespace llvm;
  if (auto *st = dyn_cast<StoreInst>(I)) return st->getValueOperand();
  if (auto *rmw = dyn_cast<AtomicRMWInst>(I)) return rmw->getValOperand();
  if (auto *cx = dyn_cast<AtomicCmpXchgInst>(I)) return cx->getNewValOperand();
  return cast<CallBase>(I)->getArgOperand(0);
}

// Can the atomic store, exchange or compare-and-swap `I` of an integer be one of a pointer?
// clang writes both alike, and the builtins without !tbaa: judged by the values then. A null
// may clear a pointer slot; a compare-and-swap to null has the pointer it compares with.
inline bool atomicMayHoldPointer(const llvm::Instruction *I) {
  using namespace llvm;
  if (!I->isAtomic() || tbaaKind(I) == TbaaKind::Scalar) return false;
  if (tbaaKind(I) == TbaaKind::Pointer) return true;
  auto *v = storedValue(I);
  auto *cx = dyn_cast<AtomicCmpXchgInst>(I);
  if (!cx && isa<Constant>(v) && cast<Constant>(v)->isNullValue()) return true;
  SmallPtrSet<const Value *, 16> seen;
  return !builtFromNonHandles(v, seen) || (cx && !builtFromNonHandles(cx->getCompareOperand(), seen));
}

// The runtime's own increment and decrement, linked into the module before the barrier passes
// (runtime/core/translate.cpp): their compare-and-swaps are of counts.
inline bool isRefcountBarrier(llvm::StringRef n) {
  return n.startswith("alaska_inc_refcount") || n.startswith("alaska_dec_refcount");
}

}  // namespace alaska

// The store design's header defines alaska::intStoreBarrier(I), from the helpers above.
#if ALASKA_REFCOUNT_STORE_DESIGN_TBAA
#include <alaska/RefcountStoresTbaa.h>
#elif ALASKA_REFCOUNT_STORE_DESIGN_A
#include <alaska/RefcountStoresA.h>
#endif

namespace alaska {

#if !ALASKA_REFCOUNT_STORE_DESIGN_TBAA && !ALASKA_REFCOUNT_STORE_DESIGN_A
// ALASKA_REFCOUNT_STORE_DESIGN=pointer: no other integer store is counted.
inline StoreBarrier intStoreBarrier(const llvm::Instruction *) { return StoreBarrier::None; }
#endif

inline StoreBarrier storeBarrier(const llvm::Instruction *I, llvm::Type *t) {
  if (!typeMayHoldHandle(t)) return StoreBarrier::None;
  if (t->isPtrOrPtrVectorTy() || countIntStores() || atomicMayHoldPointer(I))
    return StoreBarrier::Full;
  return intStoreBarrier(I);
}

// Is a store `I` of a value of type `t` a refcount barrier site at all?
inline bool storeMayHoldHandle(const llvm::Instruction *I, llvm::Type *t) {
  return storeBarrier(I, t) != StoreBarrier::None;
}

// The 64-bit words of `v` (a typeMayHoldHandle value) that can be handles, as pointers,
// in a fixed order: the barriers decompose a store's new value and the slot's old value
// alike, word for word. An integer word goes through inttoptr.
inline void handleWords(llvm::IRBuilder<> &b, llvm::Value *v,
                        llvm::SmallVectorImpl<llvm::Value *> &out) {
  using namespace llvm;
  Type *t = v->getType();
  Type *i64 = b.getInt64Ty();
  Type *ptr = PointerType::getUnqual(b.getContext());
  if (t->isPointerTy()) {
    out.push_back(v);
  } else if (auto *it = dyn_cast<IntegerType>(t)) {
    unsigned n = it->getBitWidth() / 64;
    for (unsigned k = 0; k < n; k++) {
      Value *w = k ? b.CreateLShr(v, k * 64) : v;
      out.push_back(b.CreateIntToPtr(it->getBitWidth() == 64 ? w : b.CreateTrunc(w, i64), ptr));
    }
  } else if (auto *vt = dyn_cast<FixedVectorType>(t)) {
    unsigned lanes = vt->getNumElements();
    if (vt->getElementType()->isPointerTy()) {
      for (unsigned k = 0; k < lanes; k++) out.push_back(b.CreateExtractElement(v, k));
      return;
    }
    unsigned bits = vt->getElementType()->getIntegerBitWidth() * lanes;
    if (bits % 64) return handleWords(b, b.CreateBitCast(v, b.getIntNTy(bits)), out);
    Value *w = b.CreateBitCast(v, FixedVectorType::get(i64, bits / 64));
    for (unsigned k = 0; k < bits / 64; k++)
      out.push_back(b.CreateIntToPtr(b.CreateExtractElement(w, k), ptr));
  } else if (auto *st = dyn_cast<StructType>(t)) {
    for (unsigned k = 0; k < st->getNumElements(); k++)
      if (typeMayHoldHandle(st->getElementType(k)))
        handleWords(b, b.CreateExtractValue(v, k), out);
  } else if (auto *at = dyn_cast<ArrayType>(t)) {
    if (typeMayHoldHandle(at->getElementType()))
      for (unsigned k = 0; k < at->getNumElements(); k++)
        handleWords(b, b.CreateExtractValue(v, k), out);
  }
}

// A masked vector store: llvm.masked.store / compressstore, llvm.vp.store. The vectorisers
// make them of conditional copies with AVX2 and later (and alaska-config passes
// -march=native). `evl` is the vp explicit vector length; `kind` its storeBarrier. A
// scatter of handles is a store per lane by now (AlaskaExpandGathersPass).
struct MaskedStore {
  llvm::Intrinsic::ID id;
  llvm::Value *val, *ptr, *mask, *evl;
  llvm::Align align;
  StoreBarrier kind;
};

inline std::optional<MaskedStore> maskedStore(llvm::Instruction *I) {
  using namespace llvm;
  auto *ii = dyn_cast<IntrinsicInst>(I);
  if (!ii) return std::nullopt;
  Intrinsic::ID id = ii->getIntrinsicID();
  auto paramAlign = [&](unsigned k) { return ii->getParamAlign(k).valueOrOne(); };
  MaskedStore m{id, nullptr, nullptr, nullptr, nullptr, Align(1), StoreBarrier::None};
  switch (id) {
    case Intrinsic::masked_store:
      m.align = cast<ConstantInt>(ii->getArgOperand(2))->getAlignValue();
      m.mask = ii->getArgOperand(3);
      break;
    case Intrinsic::masked_compressstore:
      m.align = paramAlign(1);
      m.mask = ii->getArgOperand(2);
      break;
    case Intrinsic::vp_store:
      m.align = paramAlign(1);
      m.mask = ii->getArgOperand(2);
      m.evl = ii->getArgOperand(3);
      break;
    default:
      return std::nullopt;
  }
  // All of them take the value, then the pointer; other intrinsics may have no operands.
  m.val = ii->getArgOperand(0);
  m.ptr = ii->getArgOperand(1);
  if (!isa<FixedVectorType>(m.val->getType())) return std::nullopt;
  m.kind = storeBarrier(I, m.val->getType());
  if (m.kind == StoreBarrier::None) return std::nullopt;
  return m;
}

// The lanes of `m` that are written (vp: below the explicit vector length too).
inline llvm::Value *maskedStoreLanes(llvm::IRBuilder<> &b, const MaskedStore &m) {
  using namespace llvm;
  if (!m.evl) return m.mask;
  auto *mt = cast<FixedVectorType>(m.mask->getType());
  Value *step = b.CreateStepVector(FixedVectorType::get(m.evl->getType(), mt->getNumElements()));
  Value *below = b.CreateICmpULT(step, b.CreateVectorSplat(mt->getNumElements(), m.evl));
  return b.CreateAnd(m.mask, below);
}

// The values `m` overwrites, loaded under the same lanes with null elsewhere. A
// compress-store writes its selected lanes to the first popcount(mask) elements.
inline llvm::Value *maskedStoreOld(llvm::IRBuilder<> &b, const MaskedStore &m) {
  using namespace llvm;
  Type *t = m.val->getType();
  Value *zero = Constant::getNullValue(t);
  Value *lanes = maskedStoreLanes(b, m);
  switch (m.id) {
    case Intrinsic::masked_compressstore: {
      unsigned n = cast<FixedVectorType>(t)->getNumElements();
      Value *pop = b.CreateUnaryIntrinsic(Intrinsic::ctpop, b.CreateBitCast(lanes, b.getIntNTy(n)));
      Value *step = b.CreateStepVector(FixedVectorType::get(b.getIntNTy(n), n));
      Value *prefix = b.CreateICmpULT(step, b.CreateVectorSplat(n, pop));
      return b.CreateMaskedLoad(t, m.ptr, m.align, prefix, zero, "old_handle");
    }
    default:
      return b.CreateMaskedLoad(t, m.ptr, m.align, lanes, zero, "old_handle");
  }
}

// Metadata kind attached by RefcountInc to a store whose INCREMENT barrier it elided
// as a redundant self-copy (Tier 2). RefcountDec elides the matching DECREMENT barrier
// iff this tag is present. RefcountInc is the sole decider/writer; RefcountDec only
// reads it and never recomputes the predicate -- so the two passes cannot disagree and
// asymmetric elision (which would leak or prematurely free) is impossible.
static constexpr const char *kRefcountElidedMD = "alaska.refcount.elided";

// Underlying object of `p`, looking through alaska_translate(). Plain
// getUnderlyingObject stops at that opaque call and never reaches the alloca / sret
// arg / global underneath; strip the translate wrapper(s) so callers see the real
// backing object.
inline llvm::Value *underlyingThroughTranslate(llvm::Value *p) {
  using namespace llvm;
  Value *u = getUnderlyingObject(p);
  while (auto *call = dyn_cast<CallInst>(u)) {
    auto *callee = call->getCalledFunction();
    if (callee && callee->getName() == "alaska_translate" && call->arg_size() == 1) {
      u = getUnderlyingObject(call->getArgOperand(0));
    } else {
      break;
    }
  }
  return u;
}

// Tier 1: true if `v` provably cannot be a live heap handle at runtime, so
// alaska_inc_refcount(v) is a guaranteed no-op (from_handle_safe -> nullptr; see
// runtime/core/translate.cpp) and the increment barrier can be elided. Handles
// originate only from halloc/hcalloc and always have the top (sign) bit set; globals,
// stack addresses, null, and non-negative integer constants all have it clear. There is
// no dec-side concern: the decrement barrier acts on the slot's *old* value, not on this
// one. Conservative -- anything that could carry a handle (a load, phi, select, argument,
// or any call result other than a recognized address derivation) returns false.
inline bool valueIsNeverHandle(llvm::Value *v) {
  using namespace llvm;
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

// Does the word `w` (from handleWords) provably fail the handle prefilter, so that
// alaska_inc_refcount(w) is a no-op? An integer word is judged by its known bits.
inline bool wordFailsHandlePrefilter(llvm::Value *w, const llvm::DataLayout &DL) {
  using namespace llvm;
  Value *v = w;
  if (auto *op = dyn_cast<Operator>(w); op && op->getOpcode() == Instruction::IntToPtr)
    v = op->getOperand(0);
  if (v->getType()->isPointerTy()) return valueIsNeverHandle(v);
  if (!v->getType()->isIntegerTy(64)) return false;
  return knownBitsFailHandlePrefilter(computeKnownBits(v, DL));
}

// Does lane `k` of the <N x i64> `v` provably fail the handle prefilter?
inline bool laneFailsHandlePrefilter(llvm::Value *v, unsigned k, const llvm::DataLayout &DL) {
  using namespace llvm;
  unsigned n = cast<FixedVectorType>(v->getType())->getNumElements();
  return knownBitsFailHandlePrefilter(computeKnownBits(v, APInt::getOneBitSet(n, k), DL));
}

// Do all the words handleWords takes from `v` provably fail the handle prefilter?
// Judged from `v` itself, emitting no IR: a pointer by valueIsNeverHandle, an integer
// or integer vector by its known bits, a pointer vector or aggregate only if constant.
inline bool wordsFailHandlePrefilter(llvm::Value *v, const llvm::DataLayout &DL) {
  using namespace llvm;
  Type *t = v->getType();
  if (t->isPointerTy()) return valueIsNeverHandle(v);
  if (t->isIntOrIntVectorTy()) {
    KnownBits k;
    if (auto *vt = dyn_cast<FixedVectorType>(t)) {
      unsigned n = vt->getNumElements();
      k = computeKnownBits(v, APInt::getOneBitSet(n, n - 1), DL);
      for (unsigned j = n - 1; j-- > 0;)
        k = k.concat(computeKnownBits(v, APInt::getOneBitSet(n, j), DL));
    } else {
      k = computeKnownBits(v, DL);
    }
    for (unsigned w = 0; w + 64 <= k.getBitWidth(); w += 64)
      if (!knownBitsFailHandlePrefilter(k.extractBits(64, w))) return false;
    return true;
  }
  auto *c = dyn_cast<Constant>(v);
  if (!c) return false;
  unsigned n = 0;
  if (auto *vt = dyn_cast<FixedVectorType>(t)) n = vt->getNumElements();
  else if (auto *st = dyn_cast<StructType>(t)) n = st->getNumElements();
  else if (auto *at = dyn_cast<ArrayType>(t)) n = at->getNumElements();
  for (unsigned k = 0; k < n; k++) {
    Constant *e = c->getAggregateElement(k);
    if (!e) return false;
    if (typeMayHoldHandle(e->getType()) && !wordsFailHandlePrefilter(e, DL)) return false;
  }
  return true;
}

// Can the store `st` put a live handle into memory? It takes a barrier (storeBarrier,
// increment-only too) and not every word of its value provably fails the prefilter.
// Keep-raw asks before stack promotion makes some stack addresses handles: under it, all
// may be.
inline bool storeMayPutHandle(llvm::StoreInst *st) {
  llvm::Value *v = st->getValueOperand();
  if (v->getType()->isPointerTy() && getenv("ALASKA_STACK_PROMOTE") &&
      llvm::isa<llvm::AllocaInst>(underlyingThroughTranslate(v)))
    return true;
  return storeBarrier(st, v->getType()) != StoreBarrier::None &&
         !wordsFailHandlePrefilter(v, st->getModule()->getDataLayout());
}

// The same for a masked store (maskedStore).
inline bool maskedStoreMayPutHandle(llvm::Instruction *I) {
  auto m = maskedStore(I);
  return m && !wordsFailHandlePrefilter(m->val, I->getModule()->getDataLayout());
}

// True if `p` may point into a region keep-raw left on the libc allocator (a producer
// tagged !alaska.keepraw, see Replacement.cpp), looking through alaska_translate (a phi
// or select of the region is translated). On refcount builds keep-raw only keeps a
// region no handle can be stored into and no phi or select merges with another
// pointer, so the barriers skip it: the dec would read what libc left in the slot.
inline bool mayBeKeptRaw(llvm::Value *p) {
  using namespace llvm;
  SmallVector<const Value *, 4> objs;
  SmallPtrSet<const Value *, 4> translates;
  getUnderlyingObjects(p, objs, nullptr, 0);
  for (unsigned k = 0; k < objs.size(); k++) {
    auto *call = dyn_cast<CallInst>(objs[k]);
    if (!call) continue;
    if (call->getMetadata("alaska.keepraw")) return true;
    auto *callee = call->getCalledFunction();
    if (callee && callee->getName() == "alaska_translate" && call->arg_size() == 1 &&
        translates.insert(call).second)
      getUnderlyingObjects(call->getArgOperand(0), objs, nullptr, 0);
  }
  return false;
}

// Like underlyingThroughTranslate, but also accumulates the *constant byte offset* from
// the base (so two stores to the same field can be recognized as the same slot). Strips
// constant-offset GEPs/bitcasts and alaska_translate wrappers in a loop; stops at the
// first thing it cannot see through (e.g. a variable-index GEP), returning that value as
// the base.
inline llvm::Value *baseAndConstOffset(llvm::Value *p, const llvm::DataLayout &DL,
                                       llvm::APInt &off) {
  using namespace llvm;
  Value *cur = p;
  while (true) {
    cur = cur->stripAndAccumulateConstantOffsets(DL, off, /*AllowNonInbounds=*/true);
    auto *call = dyn_cast<CallInst>(cur);
    if (call && call->getCalledFunction() &&
        call->getCalledFunction()->getName() == "alaska_translate" &&
        call->arg_size() == 1) {
      cur = call->getArgOperand(0);
      continue;
    }
    return cur;
  }
}

// True if `cb` is alaska_translate(x) -- a pure address derivation that produces no new
// heap reference and does not store to the slot we care about.
inline bool isAlaskaTranslate(const llvm::CallBase *cb) {
  auto *f = cb->getCalledFunction();
  return f && f->getName() == "alaska_translate" && cb->arg_size() == 1;
}

// Tier 2: is store `S` a redundant self-copy `*P = *P` -- storing back into a slot the
// very value just loaded from it, with nothing in between that could change the slot?
// If so, the increment of the new value and the decrement of the (identical) old value
// cancel, so BOTH barriers can be elided.
//
// SOUND and conservative (a wrong "yes" drops a net decrement -> premature free, or a
// net increment -> leak). We restrict to the case that is locally provable:
//   (1) the stored value is a non-volatile, non-atomic load L, and S is neither;
//   (2) L and S are in the SAME basic block, L before S -- the "window" between them is
//       then exactly the straight-line instructions, with no control flow or loop
//       back-edge to reason about (cross-block self-copies are left instrumented);
//   (3) L and S address the IDENTICAL slot: their pointers reduce (through
//       alaska_translate + constant offsets) to the same base SSA value and the same
//       constant offset, so they compute the same address; and
//   (4) nothing in the window writes that slot or anything that might alias it: every
//       instruction between L and S is a pure/read-only op, an alaska_translate, a
//       harmless intrinsic, or a store provably to DIFFERENT bytes of the same base.
//       Any other call (could write through an aliasing pointer), any
//       not-provably-disjoint store, or any other memory write disqualifies it.
inline bool storeIsRedundantSelfCopy(llvm::StoreInst *S, const llvm::DataLayout &DL) {
  using namespace llvm;

  // (1) value being stored is a non-volatile load. Not an atomic one either: another
  // thread's exchange between L and S decs the value L read, which S then stores uncounted.
  auto *L = dyn_cast<LoadInst>(S->getValueOperand()->stripPointerCasts());
  if (!L) return false;
  if (L->isVolatile() || S->isVolatile() || L->isAtomic() || S->isAtomic()) return false;

  // (2) same basic block, L before S.
  if (L->getParent() != S->getParent()) return false;

  // (3) identical slot: same base SSA value AND same accumulated constant offset.
  unsigned sbits = DL.getIndexTypeSizeInBits(S->getPointerOperand()->getType());
  unsigned lbits = DL.getIndexTypeSizeInBits(L->getPointerOperand()->getType());
  APInt soff(sbits, 0), loff(lbits, 0);
  Value *sbase = baseAndConstOffset(S->getPointerOperand(), DL, soff);
  Value *lbase = baseAndConstOffset(L->getPointerOperand(), DL, loff);
  if (sbase != lbase) return false;
  if (sbits != lbits || soff != loff) return false;

  // (4) clean window: walk straight-line from L to S.
  for (Instruction *I = L->getNextNode(); I && I != S; I = I->getNextNode()) {
    if (auto *cb = dyn_cast<CallBase>(I)) {
      if (isAlaskaTranslate(cb)) continue;
      if (auto *ii = dyn_cast<IntrinsicInst>(I)) {
        Intrinsic::ID id = ii->getIntrinsicID();
        if (id == Intrinsic::lifetime_start || id == Intrinsic::lifetime_end ||
            id == Intrinsic::dbg_value || id == Intrinsic::dbg_declare ||
            id == Intrinsic::dbg_label)
          continue;
      }
      return false;  // any other call might write the slot through an aliasing pointer.
    }
    if (auto *st = dyn_cast<StoreInst>(I)) {
      APInt o(DL.getIndexTypeSizeInBits(st->getPointerOperand()->getType()), 0);
      Value *b = baseAndConstOffset(st->getPointerOperand(), DL, o);
      // Safe only if provably DIFFERENT bytes of the same base (stores may be vectors).
      if (b == sbase && o.getBitWidth() == soff.getBitWidth()) {
        int64_t lo = o.getSExtValue(), slo = soff.getSExtValue();
        int64_t hi = lo + DL.getTypeStoreSize(st->getValueOperand()->getType()).getFixedValue();
        int64_t shi = slo + DL.getTypeStoreSize(S->getValueOperand()->getType()).getFixedValue();
        if (hi <= slo || shi <= lo) continue;
      }
      return false;  // our slot, or an unknown / possibly-aliasing target.
    }
    if (I->mayWriteToMemory()) return false;  // atomicrmw / cmpxchg / fence / volatile.
  }
  return true;
}

}  // namespace alaska
