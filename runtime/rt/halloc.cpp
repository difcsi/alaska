/*
 * This file is part of the Alaska Handle-Based Memory Management System
 *
 * Copyright (c) 2024, Nick Wanninger <ncw@u.northwestern.edu>
 * Copyright (c) 2024, The Constellation Project
 * All rights reserved.
 *
 * This is free software.  You are permitted to use, redistribute,
 * and modify it as specified in the file "LICENSE".
 */

// #define MALLOC_BYPASS

#ifdef MALLOC_BYPASS
#include <malloc.h>
#endif

#include <ck/stack.h>
#include <ck/queue.h>
#include <ck/vec.h>
#include <ck/set.h>
#include <alaska/Runtime.hpp>
#include <alaska/ThreadCache.hpp>
#include <alaska/EventCounters.hpp>
#include <alaska.h>
#include <alaska/NoStop.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#if ALASKA_ENABLE_LIBALLOCS
#include <alaska/liballocs_allocator.h>
#endif



// TODO: don't have this be global!
static __thread alaska::ThreadCache *g_tc = nullptr;

#if ALASKA_ENABLE_REFCOUNT
// Defined in refcount.cpp: on free, decrement the reference counts of the handles
// the object held (see alaska_hfree_now).
extern "C" void alaska_hfree_dec_children(void *ptr);
#endif

#if ALASKA_ENABLE_LIBALLOCS
// rt/liballocs_export.cpp
extern "C" unsigned long alaska_object_size(void *backing);

// The base of the object, where its trailer is found from. For a sized object that is
// the mapping's backing pointer; for a HUGE object there is no mapping -- the value
// halloc returned IS the raw backing pointer. Returns null only for a freed/invalid
// sized handle. (Huge raw pointers are positive, so from_handle_safe returns null for
// them -- that is exactly the huge case.)
static inline void *alaska_liballocs_backing_base(void *result) {
  auto *m = alaska::Mapping::from_handle_safe(result);
  if (m == nullptr) return result;            // huge object: result is the backing base
  return m->is_free() ? nullptr : m->get_pointer();
}
#endif


// A thread's cache is retired when the thread ends, from this key's destructor,
// which runs however it ends. A key destructor that runs after it on the thread
// and allocates or frees gets a fresh cache, which sets the key again, so it is
// retired in the next round of destructors.
static pthread_key_t tc_exit_key;
static pthread_once_t tc_exit_once = PTHREAD_ONCE_INIT;
static void tc_thread_exit(void *tc) {
  alaska::Runtime::get().retire_threadcache((alaska::ThreadCache *)tc);
  g_tc = nullptr;
}
static void tc_exit_key_init(void) { pthread_key_create(&tc_exit_key, tc_thread_exit); }

alaska::ThreadCache *get_tc_r(void) {
  if (unlikely(g_tc == nullptr)) {
    g_tc = alaska::Runtime::get().new_threadcache();
    pthread_once(&tc_exit_once, tc_exit_key_init);
    pthread_setspecific(tc_exit_key, g_tc);
  }
  return g_tc;
}
alaska::LockedThreadCache get_tc(void) { return *get_tc_r(); }




static void *_halloc(size_t sz, int zero) {
  void *result = get_tc()->halloc(sz, zero);

  // This seems right...
  if (result == NULL) errno = ENOMEM;
  else {
#if ALASKA_ENABLE_LIBALLOCS
    // The trailer is written through the base after a site cache miss has asked liballocs:
    // hold the object there.
    alaska::Hold hold(result);
    alaska_liballocs_type_object(alaska_liballocs_backing_base(result), 0);
#endif
#if ALASKA_ENABLE_EVENT_COUNTERS
    alaska::events::halloc_event();
#endif
  }
  return result;
}


void *halloc(size_t sz) noexcept {
#ifdef MALLOC_BYPASS
  return ::malloc(sz);
#endif
  // Zero handle allocations. The refcount dec write-barrier reads a slot's old
  // value before overwriting it (load-before-store) and hands it to
  // alaska_dec_refcount; a first store into freshly-allocated-but-uninitialized
  // heap would otherwise dec whatever garbage was there, which the runtime can
  // decode as a bogus handle and fault on. Zeroing guarantees an as-yet-unwritten
  // slot reads as null, which dec ignores. (hcalloc already zeroes.)
  return _halloc(sz, 1);
}

void *hcalloc(size_t nmemb, size_t size) {
#ifdef MALLOC_BYPASS
  return ::calloc(nmemb, size);
#endif
  size_t sz;
  // nmemb * size must not wrap into a small object, as calloc would not.
  if (__builtin_mul_overflow(nmemb, size, &sz)) {
    errno = ENOMEM;
    return NULL;
  }
  return _halloc(sz, 1);
}

// Reallocate a handle
void *hrealloc(void *handle, size_t new_size) {
#ifdef MALLOC_BYPASS
  return ::realloc(handle, new_size);
#endif
  // If the handle is null, then this call is equivalent to malloc(size)
  if (handle == NULL) return halloc(new_size);


  auto *m = alaska::Mapping::from_handle_safe(handle);
  if (m == NULL) {
    if (!alaska::Runtime::get().heap.huge_allocator.owns(handle)) {
      log_debug("realloc edge case: not a handle %p!", handle);
      return ::realloc(handle, new_size);
    }
  }

  // If the size is equal to zero, and the handle is not null, realloc acts like free(handle)
  if (new_size == 0) {
    log_debug("realloc edge case: zero size %p!", handle);
    hfree(handle);
    return NULL;
  }

  // A size no object can have fails; the old object stays as it was.
  if (unlikely(!alaska::HugeObjectAllocator::fits(new_size))) {
    errno = ENOMEM;
    return NULL;
  }

#if ALASKA_ENABLE_LIBALLOCS
  // hrealloc carries the trailer across, if there is one (a malloc-backed huge object has none).
  bool has_trailer = m != NULL || alaska_object_size(handle) != 0;
#endif
  handle = get_tc()->hrealloc(handle, new_size);
  if (handle == NULL) {
    errno = ENOMEM;
    return NULL;
  }
#if ALASKA_ENABLE_LIBALLOCS
  // The realloc site's type, if it has one; else the type the trailer carried across. Held as in
  // _halloc.
  alaska::Hold hold(handle);
  alaska_liballocs_type_object(alaska_liballocs_backing_base(handle), has_trailer);
#endif
  return handle;
}



// The genuine backing free, whoever holds the object (see hfree).
void alaska_hfree_now(void *ptr) {
#ifdef MALLOC_BYPASS
  return ::free(ptr);
#endif
  // no-op if NULL is passed
  if (unlikely(ptr == NULL)) return;

#if ALASKA_ENABLE_EVENT_COUNTERS
  // Program-initiated free. The GC reclaim path frees via tc.hfree directly (not
  // through here), so it is tallied separately by gc_free_event and not counted here.
  alaska::events::hfree_event();
#endif

#if ALASKA_ENABLE_REFCOUNT
  // Deferred dec-on-free is the DEFAULT: move the expensive alaska_hfree_dec_children scan
  // + backing free off this hot path onto the barrier thread, which drains the per-thread
  // queue with the world stopped (see ThreadCache::defer_free / drain_deferred and
  // barrier_thread_func). Opt out with ALASKA_NO_FREE_DEC_DEFER=1 (run the scan inline
  // instead) or disable dec-on-free entirely with ALASKA_NO_FREE_DEC=1 (then the inline
  // call below is itself a no-op). The enqueue runs under tc.lock (the get_tc() LockedThreadCache).
  static int defer = -1;
  if (defer < 0) {
    bool free_dec_on = (getenv("ALASKA_NO_FREE_DEC") == nullptr);
    bool defer_off = (getenv("ALASKA_NO_FREE_DEC_DEFER") != nullptr);
    defer = (free_dec_on && !defer_off) ? 1 : 0;
  }
  if (defer) {
    get_tc()->defer_free(ptr);
    return;
  }

  // Inline path (taken only when deferral is opted out): drop the references this aggregate
  // held before its memory is recycled, so a container's outgoing handles can reach refcount
  // 0 and be reclaimed. Must run while the object is still readable -- i.e. before the
  // backing free below. A no-op if ALASKA_NO_FREE_DEC=1.
  //
  // H4: if deferred reference counting (ALASKA_DEFER_RC) is also on, apply THIS thread's own
  // pending increments before the dec-on-free scan, else a deferred inc to one of these
  // children could be undercounted into a premature free. Drain via get_tc() so it runs under
  // tc.lock (a concurrent barrier cannot then drain the same log); a no-op when deferral is off.
  get_tc()->drain_inc();
  alaska_hfree_dec_children(ptr);
#endif

#ifdef ALASKA_HTLB_SIM
  extern void alaska_htlb_sim_invalidate(uintptr_t handle);
  alaska_htlb_sim_invalidate((uintptr_t)ptr);
#endif

  // Simply ask the thread cache to free it!
#if ALASKA_ENABLE_DEFER_RC
  get_tc()->hfree_quarantined(ptr);  // a log may still hold a decrement for it
#else
  get_tc()->hfree(ptr);
#endif
}

#if ALASKA_ENABLE_LIBALLOCS
// Is the object still referenced by a count, and so for the collector to free? A count that
// drops to 0 brings it there by itself; one that never does may be a cycle's.
extern "C" int alaska_leave_to_collector(void *ptr) {
#if ALASKA_ENABLE_CYCLE_COLLECTION
#if ALASKA_ENABLE_DEFER_RC
  get_tc()->drain_inc();  // the count lacks this thread's logged increments
#endif
  // As alaska_dec_refcount_slow: no barrier frees the handle in between.
  alaska::NoStopRegion ns;
  auto *m = alaska::Mapping::from_handle_safe(ptr);
  if (m == nullptr || !alaska::Runtime::get().handle_table.is_live_handle(m)) return 0;
  if (m->get_refcount() == 0) return 0;
  alaska::Runtime::get().cycle_collector.register_candidate(m);
  return 1;
#else
  (void)ptr;
  return 0;
#endif
}
#endif

// The program's free. With liballocs loaded an object may have other holders, its lifetime
// policies: then this only lets go of it, and whoever lets go last frees it.
void hfree(void *ptr) {
#if ALASKA_ENABLE_LIBALLOCS
  if (ptr != NULL && alaska_liballocs_lifetimes()) {
    alaska::Hold hold(ptr);
    int referenced = alaska_leave_to_collector(ptr);
    if (!alaska_liballocs_let_go(alaska_liballocs_backing_base(ptr), referenced)) return;
  }
#endif
  alaska_hfree_now(ptr);
}




size_t alaska_usable_size(void *ptr) {
#ifdef MALLOC_BYPASS
  return ::malloc_usable_size(ptr);
#endif
  return get_tc()->usable_size(ptr);
}

int alaska_is_handle(void *ptr) { return alaska::Mapping::is_handle(ptr); }




template <typename Fn>
static void walk_structure(void *ptr, size_t max_depth, Fn fn) {
  auto &rt = alaska::Runtime::get();
  auto *tc = get_tc_r();
  ck::queue<void *> todo;

  auto schedule_pointer = [&](void *h, alaska::Mapping *m) {
    // is_live_handle, not valid_handle + !is_free: a slot on the allocator free list keeps
    // its invl bit clear, so is_free() would pass it and we'd walk a raw next-link as if it
    // were object data. See HandleTable::is_live_handle.
    if (not rt.handle_table.is_live_handle(m)) return;
    fn(m);
    if (todo.size() >= max_depth) return;
    todo.push(h);
  };

  auto *m = alaska::Mapping::from_handle_safe(ptr);
  // Fire off a check of the first pointer to bootstrap the localization
  schedule_pointer(ptr, m);

  while (not todo.is_empty()) {
    auto *h = todo.pop().unwrap();
    auto *m = alaska::Mapping::from_handle_safe(h);
    if (m == nullptr) continue;
    long size = tc->get_size(h);
    long elements = size / 8;

    void **cursor = (void **)m->get_pointer();
    for (long e = 0; e < elements; e++) {
      void *c = cursor[e];
      auto *m = alaska::Mapping::from_handle_safe(c);
      if (m) {
        schedule_pointer(c, m);
      }
    }
    // `cursor` is h's raw backing, held across this inner scan; keep h pinned so a barrier mid-walk
    // cannot let compaction relocate the object and dangle `cursor`. See ALASKA_KEEP_HANDLE_ALIVE.
    ALASKA_KEEP_HANDLE_ALIVE(h);
  }
}

static size_t get_page_count_for_structure(void *ptr, size_t max_depth) {
  max_depth = 256;
  ck::set<off_t> pages;
  walk_structure(ptr, max_depth, [&](alaska::Mapping *m) {
    pages.add((off_t)m->get_pointer() >> 12);
  });

  return pages.size();
}


extern "C" bool localize_structure(void *ptr) {
  auto *m = alaska::Mapping::from_handle_safe(ptr);
  if (m == nullptr) return false;
  auto *tc = get_tc_r();
  auto &rt = alaska::Runtime::get();

  size_t max_depth = 26;

  auto pages_before = get_page_count_for_structure(ptr, max_depth * 2);

  // Trigger a barrier so we can move stuff
  bool localized = rt.with_barrier([&]() {
    walk_structure(ptr, max_depth, [&](alaska::Mapping *m) {
      if (not m->is_pinned()) {
        tc->localize(*m, rt.localization_epoch);
      }
    });
  });

  auto pages_after = get_page_count_for_structure(ptr, max_depth * 2);

  if (localized)
    printf("pages: %zu, %zu (%f%%)\n", pages_before, pages_after,
        pages_after / (float)pages_before * 100.0);
  return localized;
}
