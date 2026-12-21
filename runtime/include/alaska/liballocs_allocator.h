/*
 * This file is part of the Alaska Handle-Based Memory Management System
 *
 * liballocs integration: the runtime's calls into libalaska's liballocs allocator
 * (rt/liballocs_allocator.c, built with ALASKA_ENABLE_LIBALLOCS). Each is a no-op
 * when liballocs is not loaded. Weak, so libalaska_core links without it (the
 * gtests); call through a null check. The last four are rt/liballocs_halloc.cpp's.
 */

#pragma once

#if !defined(__x86_64__)
#include <time.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Before the runtime maps anything: liballocs is initialised.
void alaska_liballocs_init(void) __attribute__((weak));
// Whether it was (liballocs loaded and initialised): set once, before any thread.
int alaska_liballocs_live(void) __attribute__((weak));
// The heap mapping, once, as one bigalloc that alaska's allocator answers for; and
// before unmapping it.
void alaska_liballocs_register_heap(void *start, unsigned long size) __attribute__((weak));
void alaska_liballocs_unregister_heap(void *start) __attribute__((weak));
// A huge object's mapping, from its mapping base, after mapping it and before
// unmapping it. Never with the world stopped, nor in a no-stop region.
void alaska_liballocs_register_huge(void *base, unsigned long mapping_size) __attribute__((weak));
void alaska_liballocs_unregister_huge(void *base) __attribute__((weak));
// Write liballocs' pending allocation site in the new object's trailer, for its type to
// be looked up when asked for, and that its owner holds it (liballocs' manual policy). A
// realloc keeps who holds it; its type is then the realloc's, as with liballocs' own malloc.
void alaska_liballocs_type_object(void *backing_base, int is_realloc) __attribute__((weak));
// Whether objects have lifetime policies: liballocs is loaded, and was built with them.
int alaska_liballocs_lifetimes(void) __attribute__((weak));
// The program frees the object: unless a count still references it (it is then the
// collector's, and keeps the hold), drops the owner's hold, liballocs' manual policy.
// Whether nobody holds it any more, and the caller must free it.
int alaska_liballocs_let_go(void *backing_base, int referenced) __attribute__((weak));
// Whether a lifetime policy other than the owner's holds the object, or the owner let go
// of it already: the collector must leave it. Reads its trailer, so also with the world stopped.
int alaska_liballocs_held(void *backing_base) __attribute__((weak));
// Give hrealloc's copy of an object the old one's type, held by the owner alone.
void alaska_liballocs_copy_type(void *new_base, void *old_base) __attribute__((weak));

// halloc or hcalloc is about to return this new object.
void alaska_liballocs_allocated(void *handle);
// hrealloc is about to return this object; whether the one it was given had a handle.
void alaska_liballocs_reallocated(void *handle, int was_handle);
// Whether an hrealloc that would change this object's address must leave it where it is,
// for a lifetime policy that holds it; and that hrealloc: the program gets a copy, and lets
// go of the object as hfree does. Null, and the object as it was, if there is no memory.
int alaska_liballocs_stays(void *handle);
void *alaska_liballocs_copy(void *handle, unsigned long new_size);

// The typed free (ALASKA_REFCOUNT_FREE=typed). The layout of an object's type, from its
// trailer and its allocation site's entry; NULL if untyped (no type or no usable site id in
// the trailer, the site's entry not yet published, liballocs not loaded, a malloc-backed huge
// object). Of a live object's base, which the caller holds. The first time for an object, its
// type is looked up, for which liballocs may be asked; not with the world stopped, when one
// whose site was never looked up has none yet.
struct alaska_type_layout;
const struct alaska_type_layout *alaska_typed_layout_of(void *backing_base) __attribute__((weak));
// The same of a base whose backing size (alaska_object_size's: the slot's, trailer included) the
// caller has: no lookup of it.
const struct alaska_type_layout *alaska_typed_layout_of_sized(void *backing_base,
    unsigned long backing_size) __attribute__((weak));
// With the world stopped: is the object's type yet to be looked up, which cannot be done now? The
// barrier then leaves it be until alaska_typed_look_up_pending, called once the world runs again,
// has done it: how many of the sites met it found. A site liballocs still knows nothing of then is
// untyped, and no longer waited for.
int alaska_typed_pending(void *backing_base) __attribute__((weak));
int alaska_typed_look_up_pending(void) __attribute__((weak));
// Each free counts itself, for ALASKA_TYPED_FREE_STATS=1's line at exit; an untyped one also
// warns, once. No lock, no allocation.
void alaska_typed_free_typed(void) __attribute__((weak));
void alaska_typed_free_untyped(void) __attribute__((weak));
// Warns, once, that an object holds handles past its type (typed_layout.h's warn_past_type).
void alaska_typed_past_type(void) __attribute__((weak));
// The typed free's other leaks by design, each warned of once, naming its cause and fix; with
// liballocs not loaded, the one warning that says so. Callers call it only when a live handle
// leaks. write(2), no lock: callable with the world stopped.
enum {
  ALASKA_TYPED_LEAK_COPY_UNTYPED,   /* a copy over an object without a type */
  ALASKA_TYPED_LEAK_COPY_UNOWNED,   /* a copy over memory not in alaska's heap: a global, ... */
  ALASKA_TYPED_LEAK_COLLECT_UNTYPED, /* the cycle collector at an object without a type */
  ALASKA_TYPED_LEAKS
};
void alaska_typed_leak(int what) __attribute__((weak));
// ALASKA_TYPED_FREE_STATS=1: nonzero (set once, before any thread), and the typed free's paths
// add the time they take to their tally, printed at exit with the free counts. Free walks
// (alaska_hfree_dec_children's), record scans (the deferred free's, at the enqueue) and copy
// decrements are timed inside, gc barriers whole: a walk in a barrier counts in both.
extern int alaska_typed_stats __attribute__((weak));
enum {
  ALASKA_TYPED_TIME_FREE,
  ALASKA_TYPED_TIME_RECORD,
  ALASKA_TYPED_TIME_COPY,
  ALASKA_TYPED_TIME_BARRIER,
  ALASKA_TYPED_TIMES
};
void alaska_typed_time(int what, unsigned long long ticks) __attribute__((weak));
// alaska_typed_time's clock: the TSC on x86-64, else nanoseconds.
static inline unsigned long long alaska_typed_now(void) {
#if defined(__x86_64__)
  return __builtin_ia32_rdtsc();
#else
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000000000ull + t.tv_nsec;
#endif
}
// Whether to time: stats asked for.
static inline int alaska_typed_timing(void) { return &alaska_typed_stats && alaska_typed_stats; }

#ifdef __cplusplus
}
#endif
