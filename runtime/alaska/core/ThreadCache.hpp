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

#pragma once

#include <alaska/heaps/Heap.hpp>
#include <alaska/heaps/HeapPage.hpp>
#include <alaska/handles/HandleTable.hpp>

#include <alaska/handles/ObjectHeader.hpp>
#include <alaska/alaska.hpp>
#include "ck/lock.h"
#include <ck/vec.h>
#include <alaska/util/RateCounter.hpp>
#include <alaska/util/NoStop.hpp>
#include <alaska/core/EventCounters.hpp>


#define TC_ALIGNED(p) ((__typeof__(p))__builtin_assume_aligned((p), sizeof(uintptr_t)))

namespace alaska {

  struct Runtime;

  // A ThreadCache is the class which manages the thread-private
  // allocations out of a shared heap. The core runtime itself does
  // *not* manage where thread caches are used. It is assumed
  // something else manages storing a pointer to a ThreadCache in some
  // thread-local variable
  class ThreadCache final : public alaska::PersistentAllocation {
   protected:
    friend class LockedThreadCache;
    friend alaska::Runtime;
    friend alaska::HeapPage;


    // Just an id for this thread cache assigned by the runtime upon creation. It's mostly
    // meaningless, meant for debugging.
    int id;


    // How many calls to the generic allocator have we had since the last 'collection'?
    long generic_count = 0;
    long generic_collect_count = 0;

    // A reference to the global runtime. This is here mainly to gain
    // access to the HandleTable and the Heap.
    alaska::Runtime &runtime;

    // Each ThreadCache now manages its own handle slab directly.
    // When the current slab is exhausted, the ThreadCache requests a new one from the HandleTable.
    alaska::HandleSlab *current_slab = nullptr;

   public:
    // A lock which is used to control access to this heap page. Mostly used to control
    // race conditions around barriers, as the rest of the heap can only be accessed through
    // a locked thread cache as a mediator
    ck::mutex lock;


    // Track allocation and free rates
    alaska::RateCounter allocation_rate;
    alaska::RateCounter free_rate;


    // How often are we getting a new heap or handle table?
    alaska::RateCounter heap_churn;
    alaska::RateCounter handle_table_churn;

   private:
    // Each thread cache owns a set of pages per size class. Following mimalloc's
    // model, pages are kept locally until thread exit — no return-during-rotation.
    // The active page is the current allocation target; rest holds full pages that
    // may be revived when remote frees arrive.
    struct SizeClassBin {
      alaska::SizedPage *active = nullptr;  // current allocation target
      struct list_head rest;                // other owned pages (via HeapPage::tc_list)
    };
    SizeClassBin bins[alaska::num_size_classes];

   public:
    ThreadCache(int id, alaska::Runtime &rt);
    ~ThreadCache();


    // Allocating data from a threadcache is broken into two
    // steps. First, we allocate a handle from the handle table. Then,
    // we allocate the data. Both of these steps have a 'fast path'
    // and a generic 'slow path'.  The core of both of the fast paths
    // is that they attempt to allocate by popping off a linked list.
    // If the linked list is empty, (or there is some other failure,
    // such as missing a HeapPage) then we drop into the generic slow
    // path.

    // Allocate a new handle table mapping
    alaska::Mapping *new_mapping(void);
    alaska::Mapping *new_mapping_generic(void);
    void free_mapping(alaska::Mapping *);


    alaska::ObjectHeader *allocate_object(size_t size, alaska::Mapping &mapping);
    alaska::ObjectHeader *allocate_object_generic(size_t size, alaska::Mapping &mapping);
    // An object for `mapping`, which is not yet pointed at it.
    alaska::ObjectHeader *allocate_object_unmapped(size_t size, alaska::Mapping &mapping);
    // Return a handle's object to its page. The mapping is left alone.
    void free_object(alaska::Mapping &mapping, void *ptr);

    // Handle allocation and deallocation routines.
    void *halloc(size_t size) alaska_attr_malloc;
    void *halloc_generic(size_t size, alaska::Mapping &m) alaska_attr_malloc;
    void *halloc_generic_empty_ht(size_t size) alaska_attr_malloc;


    // Not alaska_attr_malloc: a handle that stays a handle is returned as is.
    void *hrealloc(void *handle, size_t new_size);
    // `allow_reuse`: the reuse cache may keep the handle (ALASKA_ENABLE_REUSE_CACHE).
    // A drain or the GC frees with false: what it frees was not this thread's.
    void hfree(void *handle, bool allow_reuse = true);


    // Non-handle allocation and deallocation routines.
    //    These routines are for 'baseline' measurements with our allocator, and
    //    shows the overhead of using handles with the same underlying
    //    allocator.
    // You SHOULD NOT use this function *and* the handle allocation routine
    // in the same execution context, as it will likely cause bugs.
    void *malloc_generic(size_t size, alaska::Mapping &m) alaska_attr_malloc;
    void *malloc(size_t size, bool zero = false) alaska_attr_malloc;
    void *halloc_aligned(size_t align, size_t size) alaska_attr_malloc;
    void *malloc_aligned(size_t align, size_t size) alaska_attr_malloc;
    void *realloc(void *ptr, size_t new_size) alaska_attr_malloc;
    void free(void *ptr);


    int get_id(void) const { return this->id; }
    size_t get_size(void *handle);

#if ALASKA_ENABLE_REFCOUNT
    // Deferred dec-on-free. alaska_hfree_now queues a handle here (defer_free),
    // recording the live handles it holds, instead of paying the dec-on-free scan
    // and the free on its hot path; drain_deferred replays those decrements and
    // frees the queue. Only this thread and a world-stopped barrier touch it: both
    // run under `lock`, which the barrier holds from before it stops the world,
    // so it never stops this thread halfway through the queue.
    void defer_free(void *handle);
    void drain_deferred(void);
    // hrealloc's old handle, its value moved on: queued with no child decrements.
    void defer_free_moved(void *handle);
    // The barrier's drain: the caller holds `lock` (with_barrier holds every
    // thread cache's) and the frees go through `freer`, the caller's own cache,
    // as this cache's thread may be stopped inside its allocator. It also frees
    // the slots held_slots keeps.
    void drain_deferred_locked(ThreadCache &freer);
    // A drain outside a barrier (backpressure, thread exit) frees the objects but
    // keeps their handle slots, not live, to the next barrier's drain: another
    // thread's queue may hold a recorded decrement for one, and a slot handed out
    // again would take it. Moves them to `into` (del_threadcache: the runtime's).
    void take_held_slots(ck::vec<alaska::Mapping *> &into);
    // Put a slot a drain kept on its slab's free list (the world stopped).
    void free_slot(alaska::Mapping *m);
#if ALASKA_ENABLE_CYCLE_COLLECTION
    // Handles the GC let go of in a barrier this cache's thread ran, whose free
    // liballocs is told of only once the world runs again (rt/refcount.cpp,
    // gc_after_barrier). Only this thread touches it.
    ck::vec<alaska::Mapping *> notify_after_barrier;
#endif
#endif

#if ALASKA_ENABLE_REUSE_CACHE
    // Free every handle the reuse cache holds, through `freer`. The barrier does
    // it before any heap walk, through its own cache with the world stopped (so
    // no barrier leaves a stash behind), and del_threadcache through this one.
    void flush_reuse_cache(ThreadCache &freer);
#endif

#if ALASKA_ENABLE_DEFER_RC
    // Deferred increments (Levanoni-Petrank). The increment barrier appends the
    // target here (alaska_defer_inc) instead of doing the handle-table CAS, and
    // drain_inc applies the log in one batch: at every barrier first, before any
    // free or GC decision reads a count, and on this thread before a dec-on-free it
    // runs itself. False when the log is full: the caller increments eagerly.
    //
    // The append takes no lock but is a no-stop region, so a stopped thread has
    // never written an entry without publishing it, nor read the head the drain is
    // about to reset. The drain runs under `lock`, so the barrier never stops this
    // thread halfway through one either.
    bool defer_inc(alaska::Mapping *m) {
      alaska::NoStopRegion ns;
      size_t h = inc_log_head;
      if (unlikely(h >= inc_log_cap)) {
#if ALASKA_ENABLE_EVENT_COUNTERS
        alaska::events::rc_overflow_event();
#endif
        return false;
      }
      inc_log[h] = m;
      inc_log_head = h + 1;
#if ALASKA_ENABLE_EVENT_COUNTERS
      alaska::events::rc_deferred_event();
#endif
      return true;
    }
    void drain_inc(void);
    // The caller holds `lock` (the barrier holds every thread cache's).
    void drain_inc_locked(void);
#endif


    static ThreadCache *current() noexcept;

    void dump_info(FILE *f);

   private:
#if ALASKA_ENABLE_REFCOUNT
    void defer_free_locked(void *handle);
    void drain_deferred_early_locked(void);
    void backpressure_locked(void);
    ck::vec<void *> deferred_frees;        // handles queued by defer_free
    ck::vec<alaska::Mapping *> held_slots;  // freed outside a barrier, not live
    ck::vec<void *> deferred_child_decs;   // the live children they held at enqueue
    size_t deferred_bytes = 0;             // object bytes held by deferred_frees
#endif
#if ALASKA_ENABLE_DEFER_RC
    // Preallocated, as the append must not allocate: entries [0, inc_log_head)
    // are pending. inc_log_cap is 0 if the log could not be mapped.
    alaska::Mapping **inc_log = nullptr;
    size_t inc_log_cap = 0;
    size_t inc_log_head = 0;
#endif

#if ALASKA_ENABLE_REUSE_CACHE
    // Perceus-flavored reuse cache, one entry per size class. A handle this
    // thread frees while it is uniquely owned (refcount <= 1, not pinned, not on
    // the zero-refcount set), whose object is on this class's active page, is kept
    // here whole -- the mapping still points at the object, whose header still
    // names the mapping -- and the next halloc of the class hands it out again,
    // skipping the handle slab and the page's free list.
    //
    // The barrier frees every entry, so a stash and its reuse each run as a
    // no-stop region: a stopped thread holds no entry it has half written or
    // half taken.
    struct ReuseEntry {
      alaska::Mapping *m = nullptr;
      void *ptr = nullptr;
      alaska::SizedPage *page = nullptr;
    };
    ReuseEntry reuse_cache[alaska::num_size_classes];
    bool stash(alaska::Mapping *m, void *ptr);
    void *reuse(int cls);
#endif

    alaska::Mapping *reverse_lookup(void *heap_ptr);

    void maybe_collect(size_t size);

    // Rotate to a page with free space, acquiring from global heap if needed.
    alaska::SizedPage *rotate_sized_page(int cls);
  };




  class LockedThreadCache final {
   public:
    LockedThreadCache(ThreadCache &tc)
        : tc(tc) {
      // tc.lock.lock();
    }


    ~LockedThreadCache(void) {
      // tc.lock.unlock();
    }

    // Delete copy constructor and copy assignment operator
    LockedThreadCache(const LockedThreadCache &) = delete;
    LockedThreadCache &operator=(const LockedThreadCache &) = delete;

    // Delete move constructor and move assignment operator
    LockedThreadCache(LockedThreadCache &&) = delete;
    LockedThreadCache &operator=(LockedThreadCache &&) = delete;

    ThreadCache &operator*(void) { return tc; }
    ThreadCache *operator->(void) { return &tc; }

   private:
    ThreadCache &tc;
  };


  // Free-function allocation interface. Defined alongside ThreadCache methods in
  // ThreadCache.cpp so the compiler can inline the TC lookup and dispatch together.
  void *halloc(size_t size) noexcept;
  void *hcalloc(size_t nmemb, size_t size) noexcept;
  void *hrealloc(void *handle, size_t new_size) noexcept;
  void hfree(void *handle) noexcept;
  size_t halloc_usable_size(void *handle) noexcept;
  // `align` must be a power of two. Alignments above min_object_align give a raw
  // pointer from the huge allocator, not a handle.
  void *halloc_aligned(size_t align, size_t size) noexcept;
  // fork(): the lock a thread making its cache holds (taken before tcs_lock).
  void thread_cache_fork_lock(void);
  void thread_cache_fork_unlock(void);

  // Pointer-returning allocation interface (no handles).
  void *stub_malloc(size_t size) noexcept;
  void *stub_calloc(size_t nmemb, size_t size) noexcept;
  void *stub_realloc(void *ptr, size_t new_size) noexcept;
  void stub_free(void *ptr) noexcept;
  size_t stub_malloc_usable_size(void *ptr) noexcept;
  void *stub_malloc_aligned(size_t align, size_t size) noexcept;

  // The alignment that every halloc and stub_malloc result has. An object slot
  // is a multiple of 16 bytes plus an 8-byte ObjectHeader, so only 8 is certain.
  static constexpr size_t min_object_align = 8;

#ifndef ALASKA_LIBALLOCS_INSERT_RESERVE
#define ALASKA_LIBALLOCS_INSERT_RESERVE 0
#endif
  // Bytes at the end of every halloc'd object (handle or raw) that hold
  // liballocs' trailing insert, its per-object lifetime-policy mask: the object's
  // size (get_size, alaska_object_size) includes them, and liballocs finds the
  // insert at its end. 0 unless the build sets it. Not in stub_malloc objects.
  static constexpr size_t insert_reserve = ALASKA_LIBALLOCS_INSERT_RESERVE;









  inline alaska::Mapping *ThreadCache::new_mapping(void) {
    // Slab is guarenteed to be non-null, because it is allocated in the constructor of
    // ThreadCache.
    auto *slab = this->current_slab;

    auto &htfl = slab->get_freelist();

    auto *m = TC_ALIGNED(htfl.peek());

    if (m != nullptr) {
      htfl.pop_unchecked(m);
      return (alaska::Mapping *)m;
    }
    return new_mapping_generic();
  }

}  // namespace alaska
