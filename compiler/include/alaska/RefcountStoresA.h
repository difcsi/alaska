#pragma once

// Store design a (ALASKA_REFCOUNT_STORE_DESIGN=a), included by RefcountElision.h: the
// refcount barrier a store of an integer, integer vector or aggregate takes.
//
// The runtime decrements conservatively (dec-on-free, the copy scans and the cycle
// collector take every live handle in a heap word for a counted one), so any store that
// can put a handle in the heap increments it. The decrement, a load and a call, is
// skipped where !tbaa names a non-pointer scalar ("long"), or where an untagged or
// char-tagged store's value is built from non-handles (see builtFromNonHandles), such as
// a pair of int packed into an i64: a handle such a slot held is leaked when it is
// overwritten, never freed early. A pointer slot copied as an integer keeps the pointer
// tag of its copy. An atomic store (std::atomic<T*>) and any other untagged or
// char-tagged store take the full barrier.

namespace alaska {

inline StoreBarrier intStoreBarrier(const llvm::Instruction *I) {
  using namespace llvm;
  if (isa<StoreInst>(I) && cast<StoreInst>(I)->isAtomic()) return StoreBarrier::Full;
  switch (tbaaKind(I)) {
    case TbaaKind::Scalar:
      return StoreBarrier::IncOnly;
    case TbaaKind::Pointer:
      return StoreBarrier::Full;
    case TbaaKind::Unknown:
      break;
  }
  SmallPtrSet<const Value *, 16> seen;
  return builtFromNonHandles(storedValue(I), seen) ? StoreBarrier::IncOnly : StoreBarrier::Full;
}

}  // namespace alaska
