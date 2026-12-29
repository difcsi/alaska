#pragma once

// What the store barriers (core/translate.cpp, inlined into programs) and the copy's
// (rt/refcount.cpp) do to a count.

#include <alaska/Runtime.hpp>

extern "C" void alaska_inc_refcount_nullcount(void *ptr);
#if ALASKA_ENABLE_DEFER_RC
extern "C" void alaska_defer_inc(alaska::Mapping *m);
extern "C" void alaska_defer_dec(alaska::Mapping *m);
#endif
#if ALASKA_ENABLE_CYCLE_COLLECTION
extern "C" void alaska_dec_refcount_slow(void *ptr, int new_count);
#endif

// Validate-and-decode a word the compiler-inserted barriers hand us. The DEC
// barrier's operand is the *loaded old value* of the store target -- for a
// first store to an uninitialized slot (e.g. a caller-stack out-parameter,
// which the passes cannot prove is stack) that is arbitrary garbage, and with
// bit 63 set from_handle_safe would decode it to an out-of-table Mapping*
// whose CAS faults (observed: xmlConvertUriToPath's first `*out` store under
// the instrumented libxml2). Same filter as rt/refcount.cpp's
// word_is_live_handle: the alignment invariant, then the handle table's
// no-deref bounds/liveness check -- which also stops an in-range-garbage inc
// from CAS-corrupting a free-list link.
static ALASKA_INLINE alaska::Mapping *barrier_live_mapping(void *ptr) {
  if (!alaska::Mapping::could_be_aligned_handle(ptr)) return nullptr;
  auto *m = alaska::Mapping::from_handle(ptr);
  if (!alaska::Runtime::get().handle_table.is_live_handle(m)) return nullptr;
  return m;
}

static ALASKA_INLINE void barrier_inc(alaska::Mapping *m, void *ptr) {
#if ALASKA_ENABLE_DEFER_RC
  alaska_defer_inc(m);
  return;
#elif ALASKA_ENABLE_CYCLE_COLLECTION
  bool resurrected;
  m->inc_refcount_gc(&resurrected);
  if (unlikely(resurrected)) alaska_inc_refcount_nullcount(ptr);
#else
  m->inc_refcount();
#endif
}

static ALASKA_INLINE void barrier_dec(alaska::Mapping *m, void *ptr) {
#if ALASKA_ENABLE_DEFER_RC
  alaska_defer_dec(m);
#else
  auto new_count = m->dec_refcount();
#if ALASKA_ENABLE_CYCLE_COLLECTION
  alaska_dec_refcount_slow(ptr, (int)new_count);
#endif
#endif
}
