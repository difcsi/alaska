#pragma once

// Shared helpers for the reference-count barrier passes (RefcountInc / RefcountDec).
// These passes run late in alaska-transform (after pointer->handle translate, GC
// statepoint insertion, and localPinSet pinning), so a store's pointer/value is
// typically wrapped in alaska_translate() and constant-offset GEPs/bitcasts.

#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/PatternMatch.h>
#include <llvm/Support/KnownBits.h>
#include <optional>

namespace alaska {

// Can a store of type `t` put a handle into memory? A pointer, and an integer or a
// vector of integers or pointers of 64 bits or more: InstCombine copies a pointer-sized
// struct as an i64, the vectorisers copy pointers as <N x ptr> or <N x i64>, and code
// keeps handles in uintptr_t. An aggregate holds any of these. Floating point does not
// carry handles.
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

// The bits the runtime's prefilter tests (Mapping::could_be_aligned_handle,
// runtime/alaska/alaska.hpp): a word can name a handle only with its sign bit set and
// the three bits that become the decoded Mapping*'s alignment bits clear, bits
// [ALASKA_SIZE_BITS - ALASKA_SQUEEZE_BITS, +3) (sizeof(alaska::Mapping) == 8, asserted
// there). ALASKA_SIZE_BITS is the top-level CMake's -D; ALASKA_SQUEEZE_BITS comes from
// runtime/alaska/config.h, which the top-level CMakeLists force-includes everywhere.
#if !defined(ALASKA_SIZE_BITS) || !defined(ALASKA_SQUEEZE_BITS)
#error "ALASKA_SIZE_BITS and ALASKA_SQUEEZE_BITS come from the top-level CMakeLists"
#endif
static constexpr unsigned kHandleDecodeShift = ALASKA_SIZE_BITS - ALASKA_SQUEEZE_BITS;
static constexpr unsigned kMappingAlignBits = 3;  // log2(sizeof(alaska::Mapping))

// True if the known bits of the 64-bit word at bit `base` of `kb` prove it cannot pass
// could_be_aligned_handle: its sign bit known clear, or one of the alignment bits
// known set. Such a word is never a live handle, so its inc is a no-op.
inline bool knownNotHandleWord(const llvm::KnownBits &kb, unsigned base) {
  if (kb.Zero[base + 63]) return true;
  for (unsigned k = 0; k < kMappingAlignBits; k++)
    if (kb.One[base + kHandleDecodeShift + k]) return true;
  return false;
}

// The 64-bit words of `v` (a typeMayHoldHandle value) that can be handles, as pointers,
// in a fixed order: the barriers decompose a store's new value and the slot's old value
// alike, word for word. An integer word goes through inttoptr; `neverHandle` says its
// known bits prove it cannot be a handle (knownNotHandleWord).
struct HandleWord {
  llvm::Value *word;
  bool neverHandle;
};

inline void handleWords(llvm::IRBuilder<> &b, llvm::Value *v, const llvm::DataLayout &DL,
                        llvm::SmallVectorImpl<HandleWord> &out) {
  using namespace llvm;
  Type *t = v->getType();
  Type *i64 = b.getInt64Ty();
  Type *ptr = PointerType::getUnqual(b.getContext());
  auto intWord = [&](Value *w) {
    KnownBits kb = computeKnownBits(w, DL);
    out.push_back({b.CreateIntToPtr(w, ptr), knownNotHandleWord(kb, 0)});
  };
  if (t->isPointerTy()) {
    out.push_back({v, false});
  } else if (auto *it = dyn_cast<IntegerType>(t)) {
    unsigned n = it->getBitWidth() / 64;
    for (unsigned k = 0; k < n; k++) {
      Value *w = k ? b.CreateLShr(v, k * 64) : v;
      intWord(it->getBitWidth() == 64 ? w : b.CreateTrunc(w, i64));
    }
  } else if (auto *vt = dyn_cast<FixedVectorType>(t)) {
    unsigned lanes = vt->getNumElements();
    if (vt->getElementType()->isPointerTy()) {
      for (unsigned k = 0; k < lanes; k++) out.push_back({b.CreateExtractElement(v, k), false});
      return;
    }
    unsigned bits = vt->getElementType()->getIntegerBitWidth() * lanes;
    if (bits % 64) return handleWords(b, b.CreateBitCast(v, b.getIntNTy(bits)), DL, out);
    Value *w = b.CreateBitCast(v, FixedVectorType::get(i64, bits / 64));
    for (unsigned k = 0; k < bits / 64; k++) intWord(b.CreateExtractElement(w, k));
  } else if (auto *st = dyn_cast<StructType>(t)) {
    for (unsigned k = 0; k < st->getNumElements(); k++)
      if (typeMayHoldHandle(st->getElementType(k)))
        handleWords(b, b.CreateExtractValue(v, k), DL, out);
  } else if (auto *at = dyn_cast<ArrayType>(t)) {
    if (typeMayHoldHandle(at->getElementType()))
      for (unsigned k = 0; k < at->getNumElements(); k++)
        handleWords(b, b.CreateExtractValue(v, k), DL, out);
  }
}

// A masked vector store: llvm.masked.store / scatter / compressstore, llvm.vp.store /
// scatter. The vectorisers make them of conditional copies with AVX2 and later (and
// alaska-config passes -march=native). `ptr` is the base, or the vector of pointers of
// a scatter; `evl` is the vp explicit vector length.
struct MaskedStore {
  llvm::Intrinsic::ID id;
  llvm::Value *val, *ptr, *mask, *evl;
  llvm::Align align;
};

inline std::optional<MaskedStore> maskedStore(llvm::Instruction *I) {
  using namespace llvm;
  auto *ii = dyn_cast<IntrinsicInst>(I);
  if (!ii) return std::nullopt;
  Intrinsic::ID id = ii->getIntrinsicID();
  auto paramAlign = [&](unsigned k) { return ii->getParamAlign(k).valueOrOne(); };
  MaskedStore m{id, ii->getArgOperand(0), ii->getArgOperand(1), nullptr, nullptr, Align(1)};
  switch (id) {
    case Intrinsic::masked_store:
    case Intrinsic::masked_scatter:
      m.align = cast<ConstantInt>(ii->getArgOperand(2))->getAlignValue();
      m.mask = ii->getArgOperand(3);
      break;
    case Intrinsic::masked_compressstore:
      m.align = paramAlign(1);
      m.mask = ii->getArgOperand(2);
      break;
    case Intrinsic::vp_store:
    case Intrinsic::vp_scatter:
      m.align = paramAlign(1);
      m.mask = ii->getArgOperand(2);
      m.evl = ii->getArgOperand(3);
      break;
    default:
      return std::nullopt;
  }
  if (!isa<FixedVectorType>(m.val->getType()) || !typeMayHoldHandle(m.val->getType()))
    return std::nullopt;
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
    case Intrinsic::masked_scatter:
    case Intrinsic::vp_scatter:
      return b.CreateMaskedGather(t, m.ptr, m.align, lanes, zero, "old_handle");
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

// Metadata kind attached by RefcountInc to a store whose INCREMENT barrier it elided
// as a redundant self-copy (Tier 2). RefcountDec elides the matching DECREMENT barrier
// iff this tag is present. RefcountInc is the sole decider/writer; RefcountDec only
// reads it and never recomputes the predicate -- so the two passes cannot disagree and
// asymmetric elision (which would leak or prematurely free) is impossible.
static constexpr const char *kRefcountElidedMD = "alaska.refcount.elided";

// True if `F` is the runtime's own code, which the barrier passes must never instrument
// (a barrier inside alaska_inc_refcount would recurse). translate.bc is linked in before
// they run, and PinTracking puts user functions in .text.alaska too, so the section does
// not tell them apart: the alaska_ / __alaska names do (the runtime's namespace, as
// TranslationInlinePass and StackPromote also assume).
inline bool isRuntimeFunction(const llvm::Function &F) {
  if (F.getSection().starts_with("$__ALASKA__")) return true;
  llvm::StringRef n = F.getName();
  return n.starts_with("alaska_") || n.starts_with("__alaska");
}

// True if `cb` is a translation: the `alaska.translate` marker before AlaskaLowerPass, or
// one of the alaska_translate* entry points it lowers to (the profile-selected _uncond /
// _nop / _escape variants included) -- a pure address derivation that produces no new
// heap reference and does not store to the slot we care about.
inline bool isAlaskaTranslate(const llvm::CallBase *cb) {
  auto *f = llvm::dyn_cast<llvm::Function>(cb->getCalledOperand()->stripPointerCasts());
  if (!f || cb->arg_size() != 1) return false;
  llvm::StringRef n = f->getName();
  return n == "alaska.translate" || n == "alaska_translate" || n == "alaska_translate_uncond" ||
         n == "alaska_translate_nop" || n == "alaska_translate_escape";
}

// Underlying object of `p`, looking through alaska_translate(). Plain
// getUnderlyingObject stops at that opaque call and never reaches the alloca / sret
// arg / global underneath; strip the translate wrapper(s) so callers see the real
// backing object.
inline llvm::Value *underlyingThroughTranslate(llvm::Value *p) {
  using namespace llvm;
  Value *u = getUnderlyingObject(p);
  while (auto *call = dyn_cast<CallInst>(u)) {
    if (isAlaskaTranslate(call)) {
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

// True if storing `v` provably puts no live handle into memory: each word
// valueIsNeverHandle, or an integer whose words are each knownNotHandleWord.
inline bool storeValueIsNeverHandle(llvm::Value *v, const llvm::DataLayout &DL) {
  using namespace llvm;
  Type *t = v->getType();
  if (t->isPointerTy()) return valueIsNeverHandle(v);
  if (!t->isIntOrIntVectorTy()) return !typeMayHoldHandle(t);
  unsigned bits = t->getScalarSizeInBits();
  if (bits % 64) return false;
  KnownBits kb = computeKnownBits(v, DL);
  for (unsigned k = 0; k < bits; k += 64)
    if (!knownNotHandleWord(kb, k)) return false;
  return true;
}

// True if `p` may point into a region keep-raw left on the libc allocator (a producer
// tagged !alaska.keepraw, see Replacement.cpp). On refcount builds keep-raw only keeps
// a region no handle can be stored into, so the barriers skip it: the dec would read
// what libc left in the slot.
inline bool mayBeKeptRaw(llvm::Value *p) {
  using namespace llvm;
  SmallVector<const Value *, 4> objs;
  getUnderlyingObjects(p, objs);
  for (const Value *o : objs)
    if (auto *call = dyn_cast<CallInst>(o))
      if (call->getMetadata("alaska.keepraw")) return true;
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
    if (call && isAlaskaTranslate(call)) {
      cur = call->getArgOperand(0);
      continue;
    }
    return cur;
  }
}

// Same-slot updates (below) may move the slot's word only by these links: an add or
// sub of a constant smaller than kLowBitsSpan; an or/xor with a constant below it; an
// and with a constant whose bits from kHandleDecodeShift up are all set (`& ~1`: it
// clears only low bits); a freeze; a select of such chains. They act on 64-bit (or
// wider) elements only: in narrower lanes a 64-bit word's high half is a lane's low
// bits. The and/or/xor links never change bits kHandleDecodeShift and up, the ones
// could_be_aligned_handle and the handle's id are in: a word that fails the prefilter
// still fails it, a word naming a slot still names it. (An and with a low mask, or a
// select to a constant, would turn a handle the slot held into a non-handle with its
// dec elided, a leak: those are left to rule A.) The one residual is an add/sub's carry
// or borrow out of bit kHandleDecodeShift - 1. For a real handle that is pointer
// arithmetic out of its object (handle objects are under 4096 bytes). For other data
// the word after it must also have bit 63 set and a small id, i.e. lie just above
// INT64_MIN (a negative counter has bits 29-31 set or an id beyond any slab), and name
// a live slot: the coincidence class rule A has throughout, at most once per crossing.
static constexpr uint64_t kLowBitsSpan = 1ULL << kHandleDecodeShift;

// Is `v` the same-slot chain of an update: L itself, or a link above applied to one?
// Every load in it must be the same L. Chains deeper than kSameSlotChainDepth are
// given up on (and counted), so nested selects cannot blow up compile time.
static constexpr unsigned kSameSlotChainDepth = 8;

inline bool sameSlotChain(llvm::Value *v, llvm::LoadInst *&L, unsigned depth = 0) {
  using namespace llvm;
  using namespace llvm::PatternMatch;
  if (depth > kSameSlotChainDepth) return false;
  if (v->getType()->getScalarSizeInBits() < 64) return false;
  if (auto *ld = dyn_cast<LoadInst>(v)) {
    if (L && L != ld) return false;  // a second load: another slot's value
    L = ld;
    return true;
  }
  if (auto *fr = dyn_cast<FreezeInst>(v)) return sameSlotChain(fr->getOperand(0), L, depth + 1);
  if (auto *sel = dyn_cast<SelectInst>(v))
    return sameSlotChain(sel->getTrueValue(), L, depth + 1) &&
           sameSlotChain(sel->getFalseValue(), L, depth + 1);
  Value *x;
  const APInt *c;
  if (match(v, m_c_Add(m_Value(x), m_APInt(c))) || match(v, m_Sub(m_Value(x), m_APInt(c)))) {
    if (!c->abs().ult(kLowBitsSpan)) return false;
  } else if (match(v, m_c_And(m_Value(x), m_APInt(c)))) {
    if (!(~*c).ult(kLowBitsSpan)) return false;
  } else if (match(v, m_c_Or(m_Value(x), m_APInt(c))) ||
             match(v, m_c_Xor(m_Value(x), m_APInt(c)))) {
    if (!c->ult(kLowBitsSpan)) return false;
  } else {
    return false;
  }
  return sameSlotChain(x, L, depth + 1);
}

// Tier 2: is store `S` a same-slot update -- storing back into a slot the value just
// loaded from it, unchanged or moved by a same-slot chain (above), with nothing in
// between that could change the slot? `*P = *P` (a redundant self-copy), `x->n++`,
// `x->n -= 1000`, `flags |= 4`, `*w ^= TAG`, `a[i] += 5`. If so, BOTH barriers can be
// elided: for a self-copy the inc of the new value and the dec of the (identical) old
// value cancel; for an update, if the old word was a handle h the new one either
// still names h's object (a tag flip, an interior offset: the slot's count of h is
// still right) or names nothing (the program dropped the reference: h leaks, it is
// never freed early), and a word that was no handle does not become one (but for the
// carry case above). Other arithmetic -- `s*A + C`, shifts, constants reaching bit
// 29 and up -- could turn non-handle data into a word naming a live handle, stored
// with no inc, and is left to rule A.
//
// SOUND and conservative (a wrong "yes" drops a net decrement -> premature free, or a
// net increment -> leak). We restrict to the case that is locally provable:
//   (1) the stored value is a non-volatile load L, or a same-slot chain on L;
//   (2) L and S are in the SAME basic block, L before S -- the "window" between them is
//       then exactly the straight-line instructions, with no control flow or loop
//       back-edge to reason about (cross-block self-copies are left instrumented);
//   (3) L and S address the IDENTICAL slot: their pointers reduce (through
//       alaska_translate + constant offsets) to the same base SSA value and the same
//       constant offset, and they are as wide, so they compute the same address; and
//   (4) nothing in the window writes that slot or anything that might alias it: every
//       instruction between L and S is a pure/read-only op, an alaska_translate, a
//       harmless intrinsic, or a store provably to DIFFERENT bytes of the same base.
//       Any other call (could write through an aliasing pointer), any
//       not-provably-disjoint store, or any other memory write disqualifies it: had the
//       slot changed to h2 in between, S would overwrite h2 uncounted and store L's h
//       with no inc.
inline bool storeIsSameSlotUpdate(llvm::StoreInst *S, const llvm::DataLayout &DL) {
  using namespace llvm;

  // (1) value being stored is a non-volatile load, or a same-slot chain on one.
  auto *L = dyn_cast<LoadInst>(S->getValueOperand()->stripPointerCasts());
  if (!L && S->getValueOperand()->getType()->isIntOrIntVectorTy() &&
      !sameSlotChain(S->getValueOperand(), L))
    return false;
  if (!L) return false;
  if (L->isVolatile() || S->isVolatile()) return false;
  if (DL.getTypeStoreSize(L->getType()) != DL.getTypeStoreSize(S->getValueOperand()->getType()))
    return false;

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
