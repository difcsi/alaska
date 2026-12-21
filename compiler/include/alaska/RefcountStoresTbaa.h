#pragma once

// Store design tbaa (ALASKA_REFCOUNT_STORE_DESIGN=tbaa), included by RefcountElision.h:
// the refcount barrier a store of an integer, integer vector or aggregate takes.
//
// clang's !tbaa says which integer stores can hold a pointer: the i64 store InstCombine
// makes of a struct copy keeps the field's "any pointer" tag (from the memcpy's
// !tbaa.struct), vector and masked stores keep the scalar stores' tag, and arithmetic on
// a long is tagged "long". A store whose tag names a non-pointer scalar takes no barrier,
// as in the pointer design; any other (a pointer tag, or untagged or char-tagged: a lost
// tag never becomes a premature free) the full barrier. A handle kept in a uintptr_t or
// long is not counted: such programs need --refcount-int-stores.

namespace alaska {

inline StoreBarrier intStoreBarrier(const llvm::Instruction *I) {
  return tbaaKind(I) == TbaaKind::Scalar ? StoreBarrier::None : StoreBarrier::Full;
}

}  // namespace alaska
