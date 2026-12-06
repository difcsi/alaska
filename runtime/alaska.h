#pragma once

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {

#define NOEXCEPT noexcept
#else
#define NOEXCEPT
#endif

// Allocate a handle as well as its backing memory if the runtime decides to do
// so. This is the main interface to alaska's handle system, as actually using
// handles is entirely transparent.
extern void *alaska_halloc(size_t sz) NOEXCEPT;  // __attribute__((alloc_size(1), malloc, nothrow));

// calloc a handle, returning a zeroed array of nmemb elements, each of size
// `size`
extern void *alaska_hcalloc(size_t nmemb, size_t size);

// Realloc a handle. A handle that stays under the huge-object threshold keeps its
// value: only the backing memory moves. One that crosses it (handle to raw, raw to
// handle) comes back as a new value, and the old one is freed, as realloc does.
extern void *alaska_hrealloc(void *handle, size_t sz);

// Free a given handle. Is a no-op if ptr=null.
//
// When liballocs is loaded (lifetime policies) it interposes this symbol and
// hands the call to alaska_program_free: the object is freed once no lifetime
// policy holds it. Callers that must free the object regardless use
// alaska_hfree_now.
extern void alaska_hfree(void *ptr);
// The program's free when liballocs is loaded: alaska lets go of the object as
// the program's (liballocs' release, ALASKA_REL_PROGRAM), and liballocs frees it
// if no other policy holds it. A handle still referenced (refcount > 0) is left
// to the GC, as a cycle candidate. Two kinds of handle are kept for good:
//  - in a build without reference counts, every handle the program frees (it
//    may still be referenced; a client's hold on a handle is a count): kept, and
//    never freed while liballocs is loaded;
//  - in a reference-counting build without the cycle collector, a counted handle
//    the program frees: kept, and nothing ever frees it.
// With deferred increments (the -defer presets), "referenced" is by the counts
// this thread's own increments have reached: an increment still in another
// thread's log is not seen, so a handle referenced only through it is freed (so
// is it by alaska_liballocs_free) while that thread still uses it: a use after
// free. The -defer presets are unsupported under liballocs.
// Without liballocs it is alaska_hfree_now.
extern void alaska_program_free(void *ptr);
// liballocs' real free of the object at `backing_base`, called by liballocs only,
// once no lifetime policy holds the object; it never notifies liballocs back.
// `how` is liballocs' ALASKA_REL_* flags of the release that emptied the mask
// (0 for a client's last detach). Returns 1 freed, 0 refused: a handle that is
// referenced again (liballocs then gives alaska its policy back).
extern int alaska_liballocs_free(void *backing_base, unsigned long how);
#define ALASKA_REL_IF_LAST 1ul  // GC: only if alaska's policy is the last one
#define ALASKA_REL_BARRIER 2ul  // alaska's barrier thread, the world stopped
#define ALASKA_REL_NO_DEC 4ul   // a cycle member: its out-edges are gone already
#define ALASKA_REL_PROGRAM 8ul  // the program's free

// Nonzero on the thread that is stopping, or has stopped, the world: from before
// the stop until after the release, whether or not every thread stopped. Zero on
// every other thread, and at all other times. liballocs asks, from its syscall
// trap handlers, so as not to take a lock a stopped thread may hold. Lock-free
// and async-signal-safe.
extern int alaska_world_stopped_by_me(void);

// The genuine backing free that alaska_hfree wraps, for callers that must not be
// caught by an interposed alaska_hfree: it tells liballocs now; with deferred
// dec-on-free (the default) the backing free itself waits for the queue's drain.
extern void alaska_hfree_now(void *ptr);

extern size_t alaska_usable_size(void *ptr);

// "Go do something in the runtime", whatever that means in the active service.
// Most of the time, this will lead to a "slow" stop-the-world event, as the
// runtime must know all active/locked handles in the application as to avoid
// corrupting program state.
extern void alaska_barrier(void);

// Grab the current resident set size in kilobytes from the kernel
extern long alaska_translate_rss_kb(void);

// Get the current timestamp in nanoseconds. Mainly to be used
// for (end - start) time keeping and benchmarking
extern unsigned long alaska_timestamp(void);

struct alaska_blob_config {
  uintptr_t code_start, code_end;
  void *stackmap;
};
// In barrier.cpp. A blob registers itself when it is loaded and unregisters when
// it is unloaded; the stub linked into every compiled module does both.
void alaska_blob_init(struct alaska_blob_config *cfg);
void alaska_blob_fini(struct alaska_blob_config *cfg);

// Not a good function to call. This is always an external function in the
// compiler's eyes
extern void *__alaska_leak(void *);


void alaska_mark_for_fault_TEST(void *ptr);


// Translate a handle to its backing pointer (with the handle's offset); returns
// any non-handle unchanged. Writes through the result have no store barrier.
extern void *alaska_translate(void *ptr);

// Pin a handle so its object is not moved; no-ops (and 0) on non-handles.
void alaska_pin(void *ptr);
void alaska_unpin(void *ptr);
int alaska_is_pinned(void *ptr);

// Compact the heap now, in one stop-the-world, as the barrier thread does every
// 50 ms: each sized page's objects slide down over its holes. A pinned object
// stays, as does one a stopped thread's stack or registers point into. Returns
// the bytes moved (0 without ALASKA_ENABLE_ANCHORAGE, or with ALASKA_NO_COMPACT
// set). A handle keeps its identity: only what alaska_translate gives changes.
unsigned long alaska_compact(void);

// The barrier thread's current wait between barriers, in ms: 50, longer while
// barriers fail (a thread does not stop). 0 if there is no barrier thread.
unsigned long alaska_barrier_period_ms(void);

// liballocs (rt/liballocs_export.cpp). These take a raw backing pointer, interior
// ones allowed, and never a handle. A raw object (one alaska_halloc did not make a
// handle) lives outside [alaska_heap_start(), + alaska_heap_size()).
void *alaska_heap_start(void);
unsigned long alaska_heap_size(void);
// The start of the object holding `backing`, or NULL if alaska has none there.
void *alaska_object_base(void *backing);
// That object's size, which ends with the trailing insert reserve
// (ALASKA_LIBALLOCS_INSERT_RESERVE bytes); 0 if alaska has no object there.
unsigned long alaska_object_size(void *backing);
// The handle (with offset) by which the object holding `backing` is reached, or
// NULL if it has none (a raw object, a free slot).
void *alaska_handle_for(void *backing);
// The heap page or raw mapping holding a live object at `backing`: 1 and its
// extent, or 0.
int alaska_heap_page_extent(void *backing, void **out_base, unsigned long *out_size);
// The backing base of what alaska_halloc returned (NULL for a freed handle).
void *alaska_liballocs_backing_base(void *result);
// The bytes every object reserves at its end for liballocs' insert (the build's
// ALASKA_LIBALLOCS_INSERT_RESERVE); 0: there is no room, liballocs must not write one.
unsigned long alaska_liballocs_insert_reserve(void);

// Reference counting. Compiled out unless ALASKA_ENABLE_REFCOUNT is defined (set
// by the toolchain via `alaska-config` when the runtime was built with it on).
#if ALASKA_ENABLE_REFCOUNT

// Called by the compiler's refcount passes. Both ignore anything that is not a
// live handle.
void alaska_inc_refcount(void *ptr);
void alaska_dec_refcount(void *ptr);

// The refcount of a handle, or 0 if ptr is NULL or not a handle.
unsigned long alaska_get_refcount(void *ptr);

int alaska_is_handle(void *ptr);
// Is ptr a handle that is allocated now (not freed)?
int alaska_is_live_handle(void *ptr);

// Decrement every live handle an object holds (dec-on-free). Off with
// ALASKA_NO_FREE_DEC.
void alaska_hfree_dec_children(void *ptr);
// Increment every live handle in [base, base + bytes) after a byte copy
// (copy-inc). Off with ALASKA_NO_COPY_INC.
void alaska_inc_handles_in_range(void *base, size_t bytes);

// The zero-refcount (nullcount) set.
int alaska_nullcount_map_size();
void alaska_nullcount_map_foreach(void (*fn)(void *ptr));
// Copy the set into `out` (capacity `cap`); returns the total number of entries,
// which may exceed `cap`, signalling the caller to grow the buffer and retry.
size_t alaska_nullcount_snapshot(void **out, size_t cap);
// Drop a handle from the set.
void alaska_nullcount_forget(void *ptr);
// Add a handle to the set.
void alaska_nullcount_add(void *ptr);

// Stackscan "present" side bitmap (see alaska/handles/gc_bitmaps.hpp). One bit per
// handle-table slot. `present_mark` is async-signal-safe (atomic OR) so it runs in
// the barrier signal handler; `present_clear`/`present_test` run on the barrier
// thread. `present_test` returns 1 (conservatively present) for non-handles or
// slots outside the current bitmap.
void alaska_gc_present_clear(void);
void alaska_gc_present_mark(void *handle);
int  alaska_gc_present_test(void *handle);
// How many present_mark calls have hit a handle so far (diagnostic).
unsigned long alaska_gc_present_mark_count(void);

// Reclaim now, in one stop-the-world: drain every thread's deferred frees and free
// every zero-refcount handle no stack, register or global holds. Returns the number
// freed (0 without ALASKA_ENABLE_CYCLE_COLLECTION, where only the drain runs). The
// barrier thread does the same periodically.
unsigned long alaska_refcount_reclaim(void);

// Cycle collection (Bacon & Rajan trial deletion) over the handles whose count
// dropped to a non-zero value. All three return 0 unless the runtime was built
// with ALASKA_ENABLE_CYCLE_COLLECTION.
// In one stop-the-world: drain every thread's deferred frees, collect and free the
// handles only cycles keep alive, then reclaim as alaska_refcount_reclaim does;
// returns how many the collection freed.
unsigned long alaska_collect_cycles(void);
// Number of candidate cycle roots currently buffered.
unsigned long alaska_cycle_candidate_count(void);
// Total number of handles the cycle collector has found garbage so far.
unsigned long alaska_cycles_collected(void);

#endif  // ALASKA_ENABLE_REFCOUNT




enum AlaskaCtlOperation {
  ALASKA_CTL_MARK_FOR_FAULT,
  ALASKA_CTL_RUN_BARRIER,    // arg = struct alaska_barrier_config*
  ALASKA_CTL_COMPRESS_TEST,  // arg = handle
};

typedef enum {
  ALASKA_NOT_LINKED,  // The runtime is not linked in
  ALASKA_SUCCESS,
  ALASKA_INVALID,  // Invalid handle, invalid op, etc.
  ALASKA_DECLINED,  // ALASKA_CTL_RUN_BARRIER: the barrier did not run (a thread did not stop)
} AlaskaCtlResult;


struct alaska_barrier_config {
  void (*callback)(void *user);
  void *user;
};


__attribute__((noinline)) static inline AlaskaCtlResult alaska_ctl(enum AlaskaCtlOperation op,
                                                                   uint64_t arg) {
  // Internal call to the runtime. This must be marked as weak, as the application must be able to
  // compile without the runtime linked in.
  extern AlaskaCtlResult __alaska_ctl(enum AlaskaCtlOperation op, uint64_t arg)
      __attribute__((weak));
  if (__alaska_ctl) {
    return __alaska_ctl(op, arg);
  }
  return ALASKA_NOT_LINKED;
}


#ifdef __cplusplus
}
#endif
