#pragma once

// Store design tbaa (ALASKA_REFCOUNT_STORE_DESIGN=tbaa), included by RefcountElision.h:
// the refcount barrier a store of an integer, integer vector or aggregate takes.
//
// clang's !tbaa says which integer stores can hold a pointer: the i64 store InstCombine
// makes of a struct copy keeps the field's "any pointer" tag (from the memcpy's
// !tbaa.struct), vector and masked stores keep the scalar stores' tag, and arithmetic on
// a long is tagged "long". A store whose tag names a non-pointer scalar takes no barrier,
// as in the pointer design, and so does an untagged or char-tagged one whose value is
// built from non-handles (see builtFromNonHandles), such as a pair of int packed into an
// i64; any other (a pointer tag, or untagged or char-tagged: a lost tag never becomes a
// premature free), an atomic one and one of null the full barrier. A handle kept in a uintptr_t or long, or rebuilt
// from narrower integers, is not counted: such programs need --refcount-int-stores.

namespace alaska {

inline StoreBarrier intStoreBarrier(const llvm::Instruction *I) {
  using namespace llvm;
  switch (tbaaKind(I)) {
    case TbaaKind::Scalar:
      return StoreBarrier::None;
    case TbaaKind::Pointer:
      return StoreBarrier::Full;
    case TbaaKind::Unknown:
      break;
  }
  // One of null may clear a pointer slot (std::atomic<T*>'s store(nullptr), a small memset), as
  // may any atomic one: it has nothing to increment, but the pointer it overwrites was counted.
  auto *v = storedValue(I);
  if (isa<StoreInst>(I) && cast<StoreInst>(I)->isAtomic()) return StoreBarrier::Full;
  if (isa<Constant>(v) && cast<Constant>(v)->isNullValue()) return StoreBarrier::Full;
  SmallPtrSet<const Value *, 16> seen;
  return builtFromNonHandles(v, seen) ? StoreBarrier::None : StoreBarrier::Full;
}

}  // namespace alaska
