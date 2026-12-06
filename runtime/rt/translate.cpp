/*
 * This file is part of the Alaska Handle-Based Memory Management System
 *
 * Copyright (c) 2023, Nick Wanninger <ncw@u.northwestern.edu>
 * Copyright (c) 2023, The Constellation Project
 * All rights reserved.
 *
 * This is free software.  You are permitted to use, redistribute,
 * and modify it as specified in the file "LICENSE".
 */
#include <execinfo.h>
#include <fcntl.h>
#include <malloc.h>
#include <stdint.h>
#include <sys/cdefs.h>
#include <sys/mman.h>
#include <unistd.h>

#include <alaska.h>
#include <alaska/alaska.hpp>
#include <alaska/config.h>
#include <alaska/util/utils.h>
#include <alaska/util/Logger.hpp>
#include <alaska/core/Runtime.hpp>
#include <dlfcn.h>

/**
 * Note: This file is inlined by the compiler to make locks faster.
 * Do not declare any global variables here, as they may get overwritten
 * or duplciated needlessly. (Which can lead to linker errors)
 */



extern "C" {
extern int __LLVM_StackMaps __attribute__((weak));
}

#define APPLY_OFFSET(mapped, bits) \
  (void *)((uint64_t)mapped + ((uint64_t)bits & ((1LU << ALASKA_SIZE_BITS) - 1)))



// Pin/unpin a handle so the relocating GC will not move its backing object.
// Compaction and the reclaim read the pin (see rt/barrier.cpp, rt/refcount.cpp).
// All of these are no-ops on anything but a live handle (null, a raw pointer, a
// word with bit 63 set that names no allocated slot, a freed handle), so callers
// may pass an arbitrary word, as a conservative scan finds them. Exposed as C
// symbols so header-only consumers can bind them weakly (see stackscan
// handle_query.h: ss_pin/ss_unpin).
static ALASKA_INLINE alaska::Mapping *pin_live_mapping(void *ptr) {
  if (!alaska::Mapping::could_be_aligned_handle(ptr)) return nullptr;
  auto *m = alaska::Mapping::from_handle(ptr);
  return alaska::Runtime::get().handle_table.is_live_handle(m) ? m : nullptr;
}

extern "C" void alaska_pin(void *ptr) {
  auto *m = pin_live_mapping(ptr);
  if (m == nullptr) return;
  m->set_pinned(true);
}

extern "C" void alaska_unpin(void *ptr) {
  auto *m = pin_live_mapping(ptr);
  if (m == nullptr) return;
  m->set_pinned(false);
}

// Query whether a handle is currently pinned. Returns 0 on non-handles.
extern "C" int alaska_is_pinned(void *ptr) {
  auto *m = pin_live_mapping(ptr);
  if (m == nullptr) return 0;
  return m->is_pinned() ? 1 : 0;
}

// TODO: we don't use this anymore. Do we need it?
void *alaska_translate_escape(void *ptr) {
  if (ptr == (void *)-1UL) {
    return ptr;
  }
  return alaska_translate(ptr);
}



#ifdef ALASKA_HTLB_SIM
extern void alaska_htlb_sim_track(uintptr_t handle);
#endif


#ifdef ALASKA_COUNT_TRANSLATIONS
// Temporary instrumentation: count the handle table loads of software translation.
// Only for a program that links this file once (the cross build). The increment is not
// atomic, so concurrent translations can lose counts.
static uint64_t translation_count = 0;

static void __attribute__((destructor)) print_translation_count(void) {
  printf("YUKON_SW_TRANSLATIONS=%lu\n", translation_count);
  fflush(stdout);
}
#endif




extern "C" __attribute__((always_inline)) void *alaska_translate_uncond(void *ptr) {
  auto m = alaska::Mapping::from_handle(ptr);


#if defined(ALASKA_SWAP_SUPPORT) && !defined(ALASKA_NO_HANDLE_FAULTS)
  // Check if any of the top four bits are set (pending, no read, no write, traced)
  bool shouldFault = m->should_software_fault();
  if (unlikely(shouldFault)) {
    return alaska::do_handle_fault_and_translate((int64_t)ptr);
  }
#endif


  // printf("[ALASKA] Translate %zx -> m=%zx\n", (uintptr_t)ptr, (uintptr_t)m);
  // Read the HTE
#ifdef ALASKA_COUNT_TRANSLATIONS
  translation_count++;
#endif
  void *mapped = m->get_pointer();
  //("[ALASKA] -> %zx\n", (uintptr_t)mapped);
  // Apply the offset from the pointer
  void *result = APPLY_OFFSET(mapped, (int64_t)ptr);

  return result;
}

extern "C" void *alaska_translate(void *ptr) {
#ifdef ALASKA_HTLB_SIM
  alaska_htlb_sim_track((uintptr_t)ptr);
#endif

  int64_t bits = (int64_t)ptr;
  if (unlikely(bits >= 0 || bits == -1)) {
    // translate_miss++;
    return ptr;
  }

  // translate_hit++;


  return alaska_translate_uncond(ptr);
}




extern "C" void *alaska_translate_nop(void *p) { return p; }

void alaska_release(void *ptr) {
  // This function is just a marker that `ptr` is now dead (no longer used)
  // and should not have any real meaning in the runtime
}

extern "C" uint64_t alaska_barrier_poll();
extern "C" void alaska_safepoint(void) { alaska_barrier_poll(); }

// TODO:
extern "C" void *__alaska_leak(void *ptr) { return alaska_translate(ptr); }


#if ALASKA_ENABLE_REFCOUNT
// The reference-count INCREMENT barrier, which the compiler inserts on every heap
// pointer store (see compiler/passes/RefcountInc.cpp). It lives here -- in the
// translate bitcode that alaska-transform llvm-links --internalize into each
// module -- rather than in refcount.cpp (which is only ever in libalaska.so) so
// that each call site resolves to a LOCAL direct call with the whole-word CAS
// (Mapping::inc_refcount, now inline in alaska.hpp) inlined, instead of a PLT call
// into the shared library on every store. Only the rare bookkeeping case -- a
// handle reaching refcount 1 while it is still on the zero-refcount nullcount list
// -- is handed to an out-of-line slow path (it clears the nullcount bitmap's bit, so it
// is not worth inlining and only fires after a prior dec-to-zero).
extern "C" void alaska_inc_refcount_nullcount(void *ptr);

// Deferred reference counting (Levanoni-Petrank). DEFERRAL IS A COMPILE-TIME CHOICE
// (ALASKA_ENABLE_DEFER_RC, set by the *-defer build preset): when on, the increment is appended
// to a per-thread log (alaska_defer_inc) and applied in a FIFO batch at the barrier
// (ThreadCache::drain_inc) instead of doing the scattered handle-table CAS here. alaska_defer_inc
// lives in libalaska -- this file is internalized into every module, so it must only REFERENCE
// it. When off, the barrier is byte-identical to the original eager path: no buffer, no branch.
#if ALASKA_ENABLE_DEFER_RC
extern "C" void alaska_defer_inc(alaska::Mapping *m);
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

extern "C" void alaska_inc_refcount(void *ptr) {
  auto *m = barrier_live_mapping(ptr);  // null / non-handle / garbage -> nullptr
  if (m == nullptr) return;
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

// The reference-count DECREMENT barrier (compiler-inserted on pointer overwrites:
// the old value at the store target is decremented before the store). Same inlining
// rationale as the increment above -- a local direct call with the CAS inlined
// rather than a PLT call into libalaska on every overwrite. The overwhelmingly
// common case in store-heavy code is decrementing the freshly-zeroed (null) slot
// before a first store, which returns inline here without touching the library.
// Routing a real decrement to the GC (nullcount list / cycle-candidate set) only
// happens in GC builds and is handed to an out-of-line slow path.
#if ALASKA_ENABLE_CYCLE_COLLECTION
extern "C" void alaska_dec_refcount_slow(void *ptr, int new_count);
#endif

extern "C" void alaska_dec_refcount(void *ptr) {
  auto *m = barrier_live_mapping(ptr);  // null / non-handle / garbage -> nullptr
  if (m == nullptr) return;
  auto new_count = m->dec_refcount();
#if ALASKA_ENABLE_CYCLE_COLLECTION
  alaska_dec_refcount_slow(ptr, (int)new_count);
#endif
}
#endif
