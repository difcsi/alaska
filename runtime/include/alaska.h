#pragma once

#include <stdint.h>
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

// Allocate a handle as well as it's backing memory if the runtime decides to do so.
// This is the main interface to alaska's handle system, as actually using handles is
// entirely transparent.
extern void *halloc(size_t sz) __attribute__((alloc_size(1), malloc, nothrow));

// calloc a handle, returning a zeroed array of nmemb elements, each of size `size`
extern void *hcalloc(size_t nmemb, size_t size);

// Realloc a handle. This function will always return the original handle, as it just needs to
// reallocate the backing memory. Thus, if your application relies on realloc returning something
// different, you should be careful!
extern void *hrealloc(void *handle, size_t sz);

// Free a given handle. Is a no-op if ptr=null.
//
// NOTE: with liballocs loaded, and ALASKA_ENABLE_LIBALLOCS, objects have lifetime
// policies: unless a count still references the object (the collector then keeps it),
// this drops the owner's hold (liballocs' manual policy), and it is freed now only if no
// other policy holds it; else once the last policy is detached, or by the native GC.
extern void hfree(void *ptr);

// Unconditionally free a handle's backing now, whoever holds it. This is the genuine
// backing free, what hfree() above comes down to when nothing else holds the object.
extern void alaska_hfree_now(void *ptr);

extern size_t alaska_usable_size(void *ptr);

// "Go do something in the runtime", whatever that means in the active service. Most of the time,
// this will lead to a "slow" stop-the-world event, as the runtime must know all active/locked
// handles in the application as to avoid corrupting program state.
extern void alaska_barrier(void);

// Have barriers stop and scan the calling thread, until it ends. Threads made with pthread_create
// after alaska is loaded are; another must call this before it runs code alaska compiled, or uses
// the address of an object, as a language runtime's that loads alaska later. More than once is once.
extern void alaska_join_thread(void);

// Grab the current resident set size in kilobytes from the kernel
extern long alaska_translate_rss_kb(void);

// Get the current timestamp in nanoseconds. Mainly to be used
// for (end - start) time keeping and benchmarking
extern unsigned long alaska_timestamp(void);

extern int alaska_is_handle(void *ptr);

// Translate a handle to the backing pointer (applying any embedded offset),
// faulting in / making the backing present as a side effect. If `ptr` is not a
// handle (top bit clear, or the special -1) it is returned unchanged, so this
// is safe to call on arbitrary pointers. This is normally inserted by the
// compiler at handle dereferences and lowered/inlined away by the pass pipeline.
// It is ALSO exported out-of-band as an ordinary runtime symbol from libalaska
// (runtime/core/translate.cpp, force-linked whole into libalaska -- see
// runtime/CMakeLists.txt), so hand-written code (tests, tools, liballocs glue) can
// call alaska_translate directly and resolve it at link time against -lalaska.
// Writes through the returned pointer are plain memory accesses, with no refcount
// store barrier.
extern void *alaska_translate(void *ptr);

struct alaska_blob_config {
  uintptr_t code_start, code_end;
  void *stackmap;
};
// In barrier.cpp. A blob registers itself when it is loaded and unregisters when
// it is unloaded; the stub linked into every compiled module does both.
void alaska_blob_init(struct alaska_blob_config *cfg);
void alaska_blob_fini(struct alaska_blob_config *cfg);

// On the declaration of a function alaska does not compile: calls to it by name pass handles,
// not addresses. The function must translate what it dereferences.
#define ALASKA_TAKES_HANDLES __attribute__((section(".text.alaska.takes_handles")))

// The same for calls through a function pointer, from when fn is added until it is removed (as it
// must be before its code goes away). Adding it twice counts once.
extern void alaska_add_handle_callee(void *fn);
extern void alaska_remove_handle_callee(void *fn);
extern int alaska_handle_callees;  // how many are registered

// Not a good function to call. This is always an external function in the compiler's eyes
extern void *__alaska_leak(void *);

// Reference counting. Compiled out unless ALASKA_ENABLE_REFCOUNT is defined (set
// by the toolchain via `alaska-config` when the runtime was built with it on).
// The cycle-collection API below is gated separately on ALASKA_ENABLE_CYCLE_COLLECTION.
#if ALASKA_ENABLE_REFCOUNT

// Reference counting functions for handles
// These are called automatically by the compiler's refcount passes
void alaska_inc_refcount(void *ptr);
void alaska_dec_refcount(void *ptr);
int alaska_nullcount_map_size();
void alaska_nullcount_map_foreach(void (*fn)(void* ptr));

// Copy the current set of zero-refcount handles into `out` (capacity `cap`) under
// an internal lock, returning the total number of entries (which may exceed
// `cap`, signalling the caller to grow the buffer and retry). The concurrent
// collector uses this instead of *_foreach so it iterates a private snapshot
// rather than the live map, which mutators rehash concurrently.
size_t alaska_nullcount_snapshot(void **out, size_t cap);

// Drop a handle from the zero-refcount set. (Used by the in-barrier reclaim.)
void alaska_nullcount_forget(void *ptr);

// Stackscan "present" side bitmap (see alaska/gc_bitmaps.hpp). One bit per
// handle-table slot. `present_mark` is async-signal-safe (atomic OR) so it runs in
// the barrier signal handler; `present_clear`/`present_test` run on the barrier
// thread. `present_test` returns 1 (conservatively present) for non-handles or
// slots outside the current bitmap.
void alaska_gc_present_clear(void);
void alaska_gc_present_mark(void *handle);
int  alaska_gc_present_test(void *handle);


// Get the current reference count of a handle
// Returns the refcount if ptr is a valid handle, or 0 if ptr is NULL or not a handle
unsigned long alaska_get_refcount(void *ptr);

#endif  // ALASKA_ENABLE_REFCOUNT


// Cycle detection (Anchorage). Reference counting cannot reclaim handles that
// only reference each other; these run Bacon & Rajan trial-deletion cycle
// collection under Anchorage's stop-the-world barrier. Gated on cycle collection,
// which is a strict superset of reference counting.
#if ALASKA_ENABLE_CYCLE_COLLECTION
// Force a cycle collection now, in a round of the periodic barrier; returns the
// number of cycle members freed.
unsigned long alaska_collect_cycles(void);
// Number of candidate cycle roots currently buffered.
unsigned long alaska_cycle_candidate_count(void);
// Total number of handles reclaimed by the cycle collector so far.
unsigned long alaska_cycles_collected(void);
#endif  // ALASKA_ENABLE_CYCLE_COLLECTION


#ifdef __cplusplus
}
#endif
