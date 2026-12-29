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
#include <stdio.h>
#include <sys/cdefs.h>
#include <sys/mman.h>
#include <unistd.h>

#include <alaska.h>
#include <alaska/alaska.hpp>
#include <alaska/config.h>
#include <alaska/utils.h>
#include <alaska/Logger.hpp>
#include "alaska/Runtime.hpp"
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

extern "C" void *alaska_translate_uncond(void *ptr) {
  int64_t bits = (int64_t)ptr;

  auto m = alaska::Mapping::from_handle(ptr);
  // Pull the address from the mapping
  void *mapped = m->get_pointer_fast();
  ptr = APPLY_OFFSET(mapped, bits);
  return ptr;
}

// Pin/unpin a handle so the relocating GC will not move its backing object.
// The pin stays until alaska_unpin: a barrier holds the handles it finds on
// stopped threads apart from it (HandleTable::hold). Both are
// no-ops on non-handles (from_handle_safe returns null), so callers may pass an
// arbitrary pointer. Exposed as C symbols so header-only consumers can bind
// them weakly (see stackscan handle_query.h: ss_pin/ss_unpin).
extern "C" void alaska_pin(void *ptr) {
  auto *m = alaska::Mapping::from_handle_safe(ptr);
  if (m == nullptr) return;
  m->set_pinned(true);
}

extern "C" void alaska_unpin(void *ptr) {
  auto *m = alaska::Mapping::from_handle_safe(ptr);
  if (m == nullptr) return;
  m->set_pinned(false);
}

// Query whether a handle is currently pinned. Returns 0 on non-handles.
extern "C" int alaska_is_pinned(void *ptr) {
  auto *m = alaska::Mapping::from_handle_safe(ptr);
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



extern "C" void do_handle_fault(void) { return; }


// This function is a marker, and just gets removed
// after the compiler does some magic to merge them.
__attribute__((noinline)) extern "C" void alaska_do_handle_fault_check(
    void *ptr, void *handle, void *retry);

void *alaska_translate(void *ptr) {
#ifdef ALASKA_HTLB_SIM
  alaska_htlb_sim_track((uintptr_t)ptr);
#endif

  int64_t bits = (int64_t)ptr;
  int64_t mapped_bits;
  if (unlikely(bits >= 0 || bits == -1)) {
    return ptr;
  }


  // Grab the mapping from the runtime
  auto m = alaska::Mapping::from_handle(ptr);


retry_translation:

  // Grab the pointer
  void *mapped = m->get_pointer_fast();

  // alaska_do_handle_fault_check(mapped, ptr, &&retry_translation);
  // mapped_bits = (int64_t)mapped;
  // if (unlikely(mapped_bits < 0)) {
  //   // asm volatile(
  //   //     "mov %0, %%rax\n"     // Move the label address into the RAX register
  //   //     "mov %%rax, 0(%0)\n"  // Move the label address into the RAX register
  //   //     :
  //   //     : "r"(&&retry_translation), "r"(mapped)  // Input operand
  //   //     : "%rax"                                 // Clobbers RAX
  //   // );
  //   alaska::do_handle_fault(bits);
  //   goto retry_translation;
  // }

  // load from the address for some reason
  uint8_t v;
  v = *(volatile uint8_t *)mapped;

  // Apply the offset from the pointer
  void *result = APPLY_OFFSET(mapped, bits);
  return result;
}

void alaska_release(void *ptr) {
  // This function is just a marker that `ptr` is now dead (no longer used)
  // and should not have any real meaning in the runtime
}

extern "C" uint64_t alaska_barrier_poll();
extern "C" void alaska_safepoint(void) { alaska_barrier_poll(); }

// Does fn, code outside the calling module, take handles (HandleCallees.cpp)? The escape pass asks
// before a call through a pointer.
extern "C" int alaska_is_handle_callee(void *fn);
extern "C" int alaska_takes_handles(void *fn) {
  if (likely(__atomic_load_n(&alaska_handle_callees, __ATOMIC_RELAXED) == 0)) return 0;
  return alaska_is_handle_callee(fn);
}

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
// -- is handed to an out-of-line slow path (it needs the lock-protected map, so it
// is not worth inlining and only fires after a prior dec-to-zero).
extern "C" void alaska_inc_refcount_nullcount(void *ptr);

// Deferred reference counting (Levanoni-Petrank). DEFERRAL IS A COMPILE-TIME CHOICE
// (ALASKA_ENABLE_DEFER_RC, set by the *-defer build preset): when on, the increment and the
// decrement are each appended to a per-thread log (alaska_defer_inc / alaska_defer_dec) and
// applied in a FIFO batch at the barrier (ThreadCache::drain_inc, then drain_dec) instead of
// doing the scattered handle-table CAS here. Both live in libalaska -- this file is internalized
// into every module, so it must only REFERENCE them. When off, the barriers are byte-identical
// to the original eager path: no buffer, no branch.
#if ALASKA_ENABLE_DEFER_RC
extern "C" void alaska_defer_inc(alaska::Mapping *m);
extern "C" void alaska_defer_dec(alaska::Mapping *m);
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

// Is the slot a store barrier writes on this thread's stack? The passes skip the slots they
// can prove are stack, but not a caller's local reached through an out-parameter. A stack slot
// is a root for the stack scan, not a counted reference, and an uninitialised one holds a stale
// word -- often a handle that is still live, which the decrement would drop to 0 and free.
static ALASKA_INLINE bool barrier_slot_on_stack(void *slot) {
  return (uintptr_t)slot - alaska_stack_bottom < alaska_stack_top - alaska_stack_bottom;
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

extern "C" void alaska_inc_refcount(void *ptr) {
  auto *m = barrier_live_mapping(ptr);  // null / non-handle / garbage -> nullptr
  if (m == nullptr) return;
  barrier_inc(m, ptr);
}

// The store barrier: `ptr` is being stored to `slot`.
extern "C" void alaska_inc_refcount_slot(void *ptr, void *slot) {
  auto *m = barrier_live_mapping(ptr);
  if (m == nullptr || barrier_slot_on_stack(slot)) return;
  barrier_inc(m, ptr);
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

extern "C" void alaska_dec_refcount(void *ptr) {
  auto *m = barrier_live_mapping(ptr);  // null / non-handle / garbage -> nullptr
  if (m == nullptr) return;
  barrier_dec(m, ptr);
}

// The store barrier: `ptr`, the old value at `slot`, is being overwritten.
extern "C" void alaska_dec_refcount_slot(void *ptr, void *slot) {
  auto *m = barrier_live_mapping(ptr);
  if (m == nullptr || barrier_slot_on_stack(slot)) return;
  barrier_dec(m, ptr);
}
#endif
