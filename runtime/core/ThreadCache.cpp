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

#include <alaska/ThreadCache.hpp>
#include <alaska/Logger.hpp>
#include <alaska/Runtime.hpp>
#include <alaska/SizeClass.hpp>
#include <alaska/alaska.hpp>
#include "alaska/Heap.hpp"
#include "alaska/HeapPage.hpp"
#include <alaska/utils.h>
#if ALASKA_REFCOUNT_FREE_TYPED
#include <alaska/liballocs_allocator.h>
#include <alaska/typed_layout.h>
#endif
#include <stdlib.h>  // getenv/atoi/qsort for the deferred-RC knob and drain

// Drop a freed handle from the GC's zero-refcount nullcount set (defined in
// rt/refcount.cpp, which is only linked into libalaska -- the reverse of the
// core->rt dependency -- so it is weak and the call is address-guarded, mirroring
// CycleCollector.cpp's weak bridges). Lets hfree keep the nullcount
// set in step with slot reuse.
extern "C" void alaska_nullcount_forget(void *handle) __attribute__((weak));

#if ALASKA_ENABLE_REFCOUNT
// Drop the references an object held, on free (decrement each contained handle's refcount).
// Defined in rt/refcount.cpp -- weak and address-guarded for the same core->rt link-direction
// reason as alaska_nullcount_forget above. Internally a no-op if ALASKA_NO_FREE_DEC is set.
// Used by the deferred dec-on-free path (defer_free / drain_deferred).
extern "C" void alaska_hfree_dec_children(void *handle) __attribute__((weak));
// The same for the words from `from` on: the part a shrinking hrealloc cuts off.
extern "C" void alaska_dec_children_from(void *handle, size_t from) __attribute__((weak));

// The plain decrement barrier (rt/refcount.cpp), used by the record-at-enqueue drain to
// replay the child decrements captured at enqueue time. Weak + address-guarded for the same
// core->rt link-direction reason as alaska_hfree_dec_children above.
extern "C" void alaska_dec_refcount(void *handle) __attribute__((weak));
#endif

#if ALASKA_ENABLE_CYCLE_COLLECTION
// Drop a resurrected handle from the zero-refcount nullcount set (defined in rt/refcount.cpp;
// weak + address-guarded for the same core->rt link-direction reason as the externs above).
// ThreadCache::drain_inc calls it when a deferred (possibly coalesced) increment lifts a
// handle back off refcount 0, mirroring the eager inc fast path in translate.cpp.
extern "C" void alaska_inc_refcount_nullcount(void *handle) __attribute__((weak));
// Record a handle as zero-refcount (rt/refcount.cpp; weak + address-guarded likewise).
extern "C" void alaska_nullcount_add(void *handle) __attribute__((weak));
// Route a just-decremented handle to the GC, as the eager decrement barrier does
// (rt/refcount.cpp; weak + address-guarded likewise). Used by ThreadCache::drain_dec.
extern "C" void alaska_dec_refcount_slow(void *handle, int new_count) __attribute__((weak));
#endif

// Number of bytes to reserve at the END of every sized backing allocation for a
// liballocs trailing `struct insert` (the object's type and lifetime-policy mask).
// 8 with ALASKA_ENABLE_LIBALLOCS (or injected via -DALASKA_LIBALLOCS_INSERT_RESERVE=8);
// defaults to 0 (vanilla Alaska -- no reservation, no behavior change). The reserve
// is folded into the object's size_of() so GC compaction copies the insert with the
// object; the caller's exact requested size is size_of() less the reserve and the
// alignment pad the page records beside it (requested_size_of).
#ifndef ALASKA_LIBALLOCS_INSERT_RESERVE
#define ALASKA_LIBALLOCS_INSERT_RESERVE 0
#endif


namespace alaska {



  ThreadCache::ThreadCache(int id, alaska::Runtime &rt)
      : id(id)
      , runtime(rt)
      , localizer(rt.config, *this) {
    handle_slab = runtime.handle_table.new_slab(this);
#if ALASKA_ENABLE_REFCOUNT && ALASKA_ENABLE_DEFER_RC
    // Preallocate the deferred-RC increment log ONCE. Deferral is a COMPILE-TIME choice
    // (ALASKA_ENABLE_DEFER_RC, set by the *-defer preset), so this whole block -- and the
    // per-store branch in translate.cpp -- is absent from an eager build: no buffer reserved, no
    // hot-path cost. Capacity from ALASKA_INC_LOG_CAP (entries; default 4M = 32 MiB/thread). On
    // allocation failure inc_log stays null and defer_inc reports overflow -> eager increments.
    const char *e = getenv("ALASKA_INC_LOG_CAP");
    long v = (e != nullptr) ? atol(e) : 0;
    inc_log_cap = (v > 0) ? (size_t)v : (1u << 22);
    inc_log = (alaska::Mapping **)alaska_internal_malloc(inc_log_cap * sizeof(alaska::Mapping *));
    // The decrement log likewise, from ALASKA_DEC_LOG_CAP.
    e = getenv("ALASKA_DEC_LOG_CAP");
    v = (e != nullptr) ? atol(e) : 0;
    dec_log_cap = (v > 0) ? (size_t)v : (1u << 22);
    dec_log = (alaska::Mapping **)alaska_internal_malloc(dec_log_cap * sizeof(alaska::Mapping *));
#endif
  }

  // A cache is deleted once nothing is owed by it (see Runtime::retire_threadcache), or at
  // teardown. Its pages and handle slab go back unowned, for other caches to take; left
  // owned, nobody takes them, and a cache made later at this address would think them its own.
  ThreadCache::~ThreadCache(void) {
#if ALASKA_ENABLE_REFCOUNT
    if (inc_log != nullptr) alaska_internal_free(inc_log);
#if ALASKA_ENABLE_DEFER_RC
    if (dec_log != nullptr) alaska_internal_free(dec_log);
#endif
#endif
    for (auto *&page : size_classes) {
      if (page != nullptr) runtime.heap.put_page(page);
      page = nullptr;
    }
    if (locality_page != nullptr) runtime.heap.put_page(locality_page);
    handle_slab->set_owner(nullptr);
  }


  void *ThreadCache::allocate_backing_data(const alaska::Mapping &m, size_t size) {
    // Reserve room at the end of the slot for liballocs' trailing insert (0 unless
    // the build injected a reserve). Sizing AND the page's recorded slack use the
    // padded size, so size_of() == size + reserve and the reserved tail is copied
    // intact when the GC relocates the object.
    size_t slot = size + ALASKA_LIBALLOCS_INSERT_RESERVE;
    uint8_t pad = alaska::AlignedSize(slot) - slot;  // so the exact request can be had back
    int cls = alaska::size_to_class(slot);
    SizedPage *page = size_classes[cls];
    if (unlikely(page == nullptr)) page = new_sized_page(cls);
    if (unlikely(page == nullptr)) return nullptr;  // the heap is full
    void *ptr = page->alloc(m, slot, pad);
    if (unlikely(ptr == nullptr)) {
      // This page is full: take another, if the heap has one.
      page = new_sized_page(cls);
      if (unlikely(page == nullptr)) return nullptr;
      ptr = page->alloc(m, slot, pad);
      ALASKA_ASSERT(ptr != nullptr, "a new page must have room");
    }
    return ptr;
  }




  void ThreadCache::free_allocation(const alaska::Mapping &m) {
    void *ptr = m.get_pointer();
    // Grab the page from the global heap (walk the page table).
    auto *page = this->runtime.heap.pt.get_unaligned(ptr);
    if (unlikely(page == NULL)) {
      this->runtime.heap.huge_allocator.free(ptr);
      return;
    }
    ALASKA_ASSERT(page != NULL, "calling hfree should always return a heap page");

    if (page->is_owned_by(this)) {
      log_trace("Free handle %p locally (ptr = %p)", &m, ptr);
      page->release_local(m, ptr);
    } else {
      log_trace("Free handle %p remotely (ptr = %p)", &m, ptr);
      page->release_remote(m, ptr);
    }
  }




#if ALASKA_ENABLE_REFCOUNT
  void ThreadCache::flush_reuse_class(int cls) {
    ReuseEntry &e = reuse_cache[cls];
    if (e.m == nullptr) return;
    alaska::Mapping *m = e.m;
    e = ReuseEntry{};
    // Reclaim exactly as the normal hfree_impl tail does: free the backing wherever it
    // now lives (free_allocation re-walks the page table, so a swapped-out page is freed
    // local-or-remote correctly), clear the pointer, and return the slot to the table.
    free_allocation(*m);
    m->set_pointer(nullptr);
    this->runtime.handle_table.put(m, this);
  }

  void ThreadCache::flush_reuse_cache(void) {
    for (int cls = 0; cls < alaska::num_size_classes; cls++)
      flush_reuse_class(cls);
  }
#endif


  SizedPage *ThreadCache::new_sized_page(int cls) {
#if ALASKA_ENABLE_REFCOUNT
    // The cached entry for this class lives on the page we are about to swap out; reclaim it
    // the normal way before it stops being our current page.
    flush_reuse_class(cls);
#endif
    // Get a new heap
    auto *heap = runtime.heap.get_sizedpage(alaska::class_to_size(cls), this);
    if (unlikely(heap == nullptr)) return nullptr;  // the heap is full: keep the current page

    // And set the owner
    heap->set_owner(this);

    // Swap the heaps in the thread cache
    if (size_classes[cls] != nullptr) runtime.heap.put_page(size_classes[cls]);
    size_classes[cls] = heap;

    ALASKA_ASSERT(heap->available() > 0, "New heap must have space");
    return heap;
  }


  LocalityPage *ThreadCache::new_locality_page(size_t required_size) {
    // Get a new heap
    auto *lp = runtime.heap.get_localitypage(required_size, this);
    if (unlikely(lp == nullptr)) return nullptr;  // the heap is full: keep the current page

    // Swap the heaps in the thread cache
    if (this->locality_page != nullptr) runtime.heap.put_page(this->locality_page);
    this->locality_page = lp;

    ALASKA_ASSERT(lp->available() > 0, "New heap must have space");
    return lp;
  }

  // Stub out the methods of ThreadCache
  void *ThreadCache::halloc(size_t size, bool zero) {

    // A request for no bytes gets an object, as it does from glibc's malloc: a
    // real handle, distinct from every other, that can be freed or reallocated.
    // C lets an allocator answer null instead, but code written against malloc
    // takes null to mean the allocation failed. Nothing below needs a special
    // case: the request lands in the smallest size class.

    if (unlikely(alaska::should_be_huge_object(size))) {
      log_debug("ThreadCache::halloc huge size=%zu\n", size);
      // Allocate the huge allocation.
      return this->runtime.heap.huge_allocator.allocate(size);
    }

    log_info("ThreadCache::halloc size=%zu", size);

#if ALASKA_ENABLE_REFCOUNT
    // Perceus-flavored fast path: reuse the slot+backing a uniquely-owned free stashed for
    // this size class. Classify exactly as allocate_backing_data (padded by the reserve) so
    // the class matches what the stash computed via size_of().
    {
      size_t slot = size + ALASKA_LIBALLOCS_INSERT_RESERVE;
      int cls = alaska::size_to_class(slot);
      ReuseEntry &e = reuse_cache[cls];
      if (e.m != nullptr) {
        if (e.page == size_classes[cls]) {
          Mapping *m = e.m;
          void *ptr = e.ptr;
          SizedPage *pg = e.page;
          e = ReuseEntry{};  // consume
          m->reset();        // refcount -> 0, flags cleared (matches a fresh new_mapping)
          m->set_pointer(ptr);
          // size_of() must reflect THIS request
          pg->update_size_slack(ptr, slot, alaska::AlignedSize(slot) - slot);
          // MANDATORY: the cached backing is stale (to the end of the slot, see below)
          if (zero) memset(ptr, 0, AlignedSize(slot));
          return m->to_handle();
        }
        // Stale entry (page swapped out): free it normally, then fall through to a fresh alloc.
        flush_reuse_class(cls);
      }
    }
#endif

    // Allocate a new mapping
    Mapping *m = new_mapping();
    log_info("ThreadCache::halloc mapping=%p", m);
    if (unlikely(m == nullptr)) return nullptr;  // the handle table is full

#if ALASKA_ENABLE_REFCOUNT
    // Initialize the mapping with zero refcount for compiler's refcount tracking
    m->reset();
#endif

    void *ptr = allocate_backing_data(*m, size);
    if (unlikely(ptr == nullptr)) {
      // No room for it in the heap: give the slot back and fail, as malloc does.
      m->set_pointer(nullptr);
      this->runtime.handle_table.put(m, this);
      return nullptr;
    }
    if (zero) {
      // Up to size_of(), not just the request: dec-on-free and the cycle collector read all of
      // it, and the slot is recycled. liballocs writes its insert, at the end, after this.
      memset(ptr, 0, AlignedSize(size + ALASKA_LIBALLOCS_INSERT_RESERVE));
    }

    m->set_pointer(ptr);
    return m->to_handle();
  }


  void *ThreadCache::hrealloc(void *handle, size_t new_size) {
    // TODO: There is a race here... I think its okay, as a realloc really should
    // be treated like a UAF, and ideally another thread would not access the handle
    // while it is being reallocated.


    // A size no object can have fails here, with the old object untouched.
    if (unlikely(!HugeObjectAllocator::fits(new_size))) return nullptr;

    alaska::Mapping *m = alaska::Mapping::from_handle_safe(handle);
    void *original_data = NULL;
    size_t original_size = 0;

    bool old_was_handle = m != nullptr;
    bool new_data_is_huge = alaska::should_be_huge_object(new_size);
    void *new_data = NULL;
    void *return_value = handle;


    // There are two case here:
    if (not old_was_handle) {
      // 1. The original object is a huge object, in which case the object is *not* a pointer, and
      //    we need to return a *different* value.
      original_data = handle;
      original_size = this->runtime.heap.huge_allocator.size_of(handle);
    } else {
      // 2. The original object is a handle, in which case we update the handle to point to the new
      //    data. This is the normal case.
      original_data = m->get_pointer();
      auto *page = this->runtime.heap.pt.get_unaligned(original_data);
      original_size = page->size_of(original_data);
    }

    // We should copy the minimum of the two sizes between the allocations. A handle's
    // size_of() ends with liballocs' insert, which must not land in the new object's data.
    size_t copy_size = original_size - (old_was_handle ? ALASKA_LIBALLOCS_INSERT_RESERVE : 0);
    if (copy_size > new_size) copy_size = new_size;

    // A sized slot is recycled: zero what the copy leaves of it, as halloc does. On refcount
    // builds a stale handle there is decremented by the first store over it, or by dec-on-free,
    // which reads up to size_of(). A huge object is a fresh mapping, zero already.
    auto zero_rest = [&](void *data) {
      size_t slot = this->runtime.heap.pt.get_unaligned(data)->size_of(data);
      memset((char *)data + copy_size, 0, slot - copy_size);
    };

    // A shrink frees the part it cuts off: drop the references held there, as dec-on-free would.
    // Before the old data goes. A handle cut in two is dropped too: what is left of it isn't one.
    auto drop_cut = [&] {
#if ALASKA_ENABLE_REFCOUNT
      if (new_size < original_size && &alaska_dec_children_from)
        alaska_dec_children_from(handle, new_size / sizeof(void *));
#endif
    };


    // So now we have the original data and size, we need to make a new allocation and copy things
    // across. This has four major cases:

    if (old_was_handle and new_data_is_huge) {
      // 1. handle -> huge - we need to free the original handle and return a new huge object
      new_data = this->runtime.heap.huge_allocator.allocate(new_size);  // Allocate
      if (new_data == nullptr) return nullptr;                          // Old one untouched
      memcpy(new_data, original_data, copy_size);                       // Copy
      // The insert too, as in case 3. A huge object's is just past its bytes (if it is
      // not malloc-backed).
      if (ALASKA_LIBALLOCS_INSERT_RESERVE && this->runtime.heap.huge_allocator.has_reserve())
        memcpy((char *)new_data + new_size,
               (char *)original_data + (original_size - ALASKA_LIBALLOCS_INSERT_RESERVE),
               ALASKA_LIBALLOCS_INSERT_RESERVE);
      // Free the handle, but hold its slot for a barrier epoch: a parent queued for
      // deferred dec-on-free may have recorded it, and its replayed dec must not land
      // on a reused slot (see hfree_impl / quarantine_rotate).
      hfree_impl(handle, /*quarantine_slot=*/true);
      return_value = new_data;
    } else if (not old_was_handle and new_data_is_huge) {
      // 2. huge -> huge - we need to free the original huge object and return a new huge object
      new_data = this->runtime.heap.huge_allocator.allocate(new_size);  // Allocate
      if (new_data == nullptr) return nullptr;                          // Old one untouched
      memcpy(new_data, original_data, copy_size);                       // Copy
      // The insert too (a malloc-backed huge object has none).
      if (ALASKA_LIBALLOCS_INSERT_RESERVE && this->runtime.heap.huge_allocator.has_reserve())
        memcpy((char *)new_data + new_size, (char *)original_data + original_size,
               ALASKA_LIBALLOCS_INSERT_RESERVE);
      drop_cut();                                                       // Drop what was cut off
      this->runtime.heap.huge_allocator.free(original_data);            // Free the original
      return_value = new_data;
    } else if (old_was_handle and not new_data_is_huge) {
      // 3. handle -> handle - we need to copy the data and update the handle
      new_data = this->allocate_backing_data(*m, new_size);  // Allocate
      if (new_data == nullptr) return nullptr;               // Old one untouched
      memcpy(new_data, original_data, copy_size);            // Copy
      zero_rest(new_data);                                   // Zero the rest
      // Relocate liballocs' trailing insert (the per-object lifetime-policy mask)
      // to its NEW trailing position. The size changed, so the front copy above
      // leaves the insert out and the end of the new slot
      // zero -- which loses the lifetime policy, so a still-referenced
      // object (e.g. one a pycallocs proxy keeps alive) could be reclaimed by the
      // GC after the move. original_size == size_of() includes the reserve, so the
      // old insert is at [original_size - reserve, original_size), and the new one
      // belongs in the same place in the new slot: at the end of ITS size_of().
      // That is not new_size. size_of() is the padded request rounded up to 16
      // (AlignedSize), and the end of that is where liballocs looks; new_size is
      // only the same offset when new_size + reserve happens to be a multiple of
      // 16, and otherwise the mask was copied short of where it is read.
      if (ALASKA_LIBALLOCS_INSERT_RESERVE) {
        auto *new_page = this->runtime.heap.pt.get_unaligned(new_data);
        size_t new_slot = new_page->size_of(new_data);
        memcpy((char *) new_data + (new_slot - ALASKA_LIBALLOCS_INSERT_RESERVE),
               (char *) original_data + (original_size - ALASKA_LIBALLOCS_INSERT_RESERVE),
               ALASKA_LIBALLOCS_INSERT_RESERVE);
      }
      drop_cut();                                            // Drop what was cut off
      free_allocation(*m);                                   // Free the original allocation
      m->set_pointer(new_data);                              // Update the handle
      return_value = handle;
    } else if (not old_was_handle and not new_data_is_huge) {
      // 4. huge -> handle - allocate a new handle, copy the data, and free the original huge object
      Mapping *m = new_mapping();                             // Allocate a new handle
      if (m == nullptr) return nullptr;                       // Old one untouched
      new_data = this->allocate_backing_data(*m, new_size);   // Allocate
      if (new_data == nullptr) {                              // Old one untouched
        m->set_pointer(nullptr);
        this->runtime.handle_table.put(m, this);
        return nullptr;
      }
      memcpy(new_data, original_data, copy_size);             // Copy
      zero_rest(new_data);                                    // Zero the rest
      // The insert too, if the huge object had one.
      if (ALASKA_LIBALLOCS_INSERT_RESERVE && this->runtime.heap.huge_allocator.has_reserve()) {
        auto *new_page = this->runtime.heap.pt.get_unaligned(new_data);
        memcpy((char *)new_data + (new_page->size_of(new_data) - ALASKA_LIBALLOCS_INSERT_RESERVE),
               (char *)original_data + original_size, ALASKA_LIBALLOCS_INSERT_RESERVE);
      }
      m->set_pointer(new_data);                               // Update the handle
      drop_cut();                                             // Drop what was cut off
      this->runtime.heap.huge_allocator.free(original_data);  // Free the original huge object
      return_value = m->to_handle();
    }

    return return_value;
  }


#if ALASKA_ENABLE_REFCOUNT
  // Kill-switch for the Perceus reuse-cache stash (read once, cached). Default ON.
  // ALASKA_NO_REUSE_CACHE=1 forces every free through the normal free+put path. DIAGNOSTIC:
  // a stashed entry keeps its mapping pointing at its backing, so is_live_handle() still
  // reports it live -- the in-barrier compaction (anchorage) then relocates/frees that backing
  // and the conservative scanners mutate the slot, corrupting the backing/handle free lists.
  // The synchronous (inline) free path stashes on nearly every free, so it is the heaviest
  // user; toggle this to A/B whether the reuse cache is the crash source.
  static bool reuse_cache_enabled(void) {
    static int v = -1;
    if (v < 0) v = (getenv("ALASKA_NO_REUSE_CACHE") != nullptr) ? 0 : 1;
    return v != 0;
  }
#endif

  void ThreadCache::hfree(void *handle) { this->hfree_impl(handle, /*quarantine_slot=*/false); }

  void ThreadCache::hfree_impl(void *handle, bool quarantine_slot, bool allow_reuse) {
    (void)quarantine_slot;  // unused unless ALASKA_ENABLE_REFCOUNT (deferred-drain path)
    (void)allow_reuse;      // ditto -- only gates the refcount-only reuse-cache stash below
    alaska::Mapping *m = alaska::Mapping::from_handle_safe(handle);
    if (unlikely(m == nullptr)) {
      bool worked = this->runtime.heap.huge_allocator.free(handle);
      (void)worked;
      // ALASKA_ASSERT(worked, "huge free failed");
      return;
    }

#if ALASKA_ENABLE_REFCOUNT
    // In a deferred-RC build the count is only current in a barrier, once the logs have drained.
    bool count_current = true;
#if ALASKA_ENABLE_DEFER_RC
    count_current = this->runtime.in_barrier;
#endif
    if(unlikely(count_current && m->get_refcount() > 1 )){
      alaska::printf("Warning: Freeing handle %p with a > 1 refcount %lu\n", handle, m->get_refcount());
    }
    // A count left means the handle is still stored somewhere (free(p->x) before p->x = y): that
    // store decrements it when overwritten, after this free. Recycled now, the slot can be the
    // next allocation's -- often y itself -- and that decrement lands on it. Hold the slot back
    // (quarantine_rotate releases it), as the deferred drain does, and don't stash it for reuse.
    if (count_current && m->get_refcount() > 0) {
      quarantine_slot = true;
      allow_reuse = false;
    }
#endif
#if ALASKA_ENABLE_CYCLE_COLLECTION
    // Drop this handle from the cycle collector before its slot can be recycled,
    // so a later collection never traces a stale/reused mapping.
    this->runtime.cycle_collector.forget(m);
    // Likewise drop it from the zero-refcount nullcount set: if this handle reached
    // refcount 0 (e.g. its last heap reference was overwritten) it is listed as
    // collectable garbage, and leaving it there lets a future allocation that reuses
    // this mapping slot inherit a stale "on nullcount" entry and be wrongly reclaimed.
    // Gated on the per-Mapping hint so we only take the nullcount lock when needed,
    // and address-guarded since the symbol is weak (see the declaration above).
    if (m->is_on_nullcount() && &alaska_nullcount_forget) alaska_nullcount_forget(handle);
#endif

#if ALASKA_ENABLE_REFCOUNT
    // Perceus-flavored fast path: a uniquely-owned (refcount <= 1) handle freed on the
    // SYNCHRONOUS path is the only live reference, so its slot+backing can be re-handed
    // to the next same-size allocation without aliasing any survivor. Never on the
    // deferred-drain path (quarantine_slot) -- the quarantine forbids immediate reuse
    // there (the binarytrees UAF). Stash the still-live (mapping, backing) pair instead
    // of freeing it: the page Header keeps pointing at `m`, so reuse is near-free.
    // Also decline if the handle is on the zero-refcount nullcount set: leaving such a
    // slot live (stashed) would let the barrier's reclaim_dead_handles free its backing
    // underneath us (double free). The nullcount-forget above only runs under cycle
    // collection, so guard here independently (is_on_nullcount is available under refcount).
    if (reuse_cache_enabled() && allow_reuse && !quarantine_slot && !m->is_pinned() &&
        !m->is_free() && !m->is_on_nullcount() && m->get_refcount() <= 1) {
      void *ptr = m->get_pointer();
      auto *page = this->runtime.heap.pt.get_unaligned(ptr);
      if (page != nullptr) {
        // size_of() is valid for any HeapPage; for a SizedPage it returns the padded slot
        // size, so size_to_class() recovers the page's own class. The `== size_classes[cls]`
        // check then guarantees: a SizedPage (LocalityPages are never in size_classes),
        // locally owned, and still this tc's current page for the class (so the alloc path
        // will hit it). Only stash when the per-class slot is empty -- otherwise fall
        // through to the normal free (no eviction; keeps the cache single-entry).
        int cls = alaska::size_to_class(page->size_of(ptr));
        if (cls >= 0 && cls < alaska::num_size_classes &&
            (alaska::HeapPage *)size_classes[cls] == page && reuse_cache[cls].m == nullptr) {
          // Leave the refcount as-is; it is zeroed at reuse (in halloc) so any spurious
          // inc/dec a conservative scanner makes during the stash window is wiped.
          reuse_cache[cls] = ReuseEntry{m, ptr, size_classes[cls]};
          return;
        }
      }
    }
#endif

    // Free the allocation behind a mapping
    free_allocation(*m);
    m->set_pointer(nullptr);
#if ALASKA_ENABLE_REFCOUNT
    if (quarantine_slot) {
      // Deferred-drain path: the backing is freed and the pointer cleared (so the slot's
      // backing is now 0 and HandleTable::is_live_handle already rejects it), but DON'T
      // return the slot to the allocatable pool yet. A parent still queued in some thread's
      // deferred_frees may hold this handle's value in a child word; recycling the slot now
      // lets the next allocation reuse it, after which that stale word resolves to a live
      // unrelated mapping and dec-on-free corrupts it (the binarytrees UAF). Hold the slot
      // for one barrier epoch -- quarantine_rotate releases it once every same-burst parent
      // has drained and harmlessly skipped this null-backing slot.
      quarantine_cur.push(m);
      return;
    }
#endif
    // Return the handle to the handle table.
    this->runtime.handle_table.put(m, this);
  }


#if ALASKA_ENABLE_REFCOUNT
  // Backpressure caps for deferred dec-on-free (see defer_free). Tunable; they bound how
  // long freed memory and handle slots sit undrained between barriers.
  static constexpr size_t kDeferredMaxCount = 8192;
  static constexpr size_t kDeferredMaxBytes = 8 * 1024 * 1024;  // 8 MiB queued backing
  static constexpr size_t kDeferredHugeBytes = 256 * 1024;      // >= this: free inline
  // No handle reaches defer_free's large bypass (handles stop below huge_object_thresh). It
  // frees the slot unquarantined outside the defer build: quarantine it there before raising
  // the threshold.
  static_assert(kDeferredHugeBytes > 2 * alaska::huge_object_thresh,
                "defer_free's large bypass would free handle slots without the quarantine");

  // A/B selector for how the deferred queue is drained (read once, cached).
  //   DEFAULT (B): RECORD-at-enqueue -- defer_free captures the live child handles while the
  //                 parent is still coherent (pre-reuse) and drain_deferred replays the decs
  //                 without re-reading parent memory, so freed slots can recycle immediately and
  //                 no quarantine is needed. Sound for unbounded free lag.
  //   ALASKA_FREE_DEC_REREAD=1 (A): LEGACY reread+quarantine -- drain_deferred re-reads each
  //                 parent's child words and quarantines freed slots for two barrier epochs.
  //                 UNSOUND, kept only for A/B: the child->parent free lag is unbounded (an
  //                 interior tree node is freed only after its whole sibling subtree), so a child's
  //                 slot can be released from the 2-epoch quarantine and reused before the parent
  //                 drains; the drain-time re-read then decrements the reused slot's new occupant,
  //                 undercounting a still-held node into a premature free (the binarytrees residual
  //                 UAF -- a held handle whose backing was released, faulting in alaska_translate).
  // One build carries both paths; flip at runtime to A/B them (see bench/defer_rc_ab.sh).
  static bool defer_record_enabled(void) {
    static int v = -1;
    if (v < 0) {
      // Record-mode (B) is the default; opt back into the legacy re-read drain (A) with
      // ALASKA_FREE_DEC_REREAD=1. ALASKA_FREE_DEC_RECORD is still honored as an explicit override
      // (=0 forces A, any other value forces B) so existing A/B scripts keep working.
      const char *rec = getenv("ALASKA_FREE_DEC_RECORD");
      if (getenv("ALASKA_FREE_DEC_REREAD") != nullptr) v = 0;
      else if (rec != nullptr) v = (rec[0] != '0') ? 1 : 0;
      else v = 1;
    }
    return v != 0;
  }

  // Enqueue a program-freed handle for deferred dec-on-free instead of paying the
  // alaska_hfree_dec_children scan + backing free on the freeing thread's hot path. The
  // barrier thread drains the queue (drain_deferred) with the world stopped. CALLER MUST
  // HOLD this->lock (the get_tc() LockedThreadCache provides it on the hfree path).
  //
  // We replicate, NOW at enqueue, the GC-set bookkeeping ThreadCache::hfree does eagerly
  // (cycle_collector.forget + nullcount_forget). Otherwise a queued handle whose own
  // refcount is already 0 lingers in the nullcount set and the barrier's reclaim_dead_handles
  // frees it while it still sits in our queue -> double free.
  void ThreadCache::defer_free(void *handle) {
    alaska::Mapping *m = alaska::Mapping::from_handle_safe(handle);

    // Huge objects have no mapping and hold a lot of memory: never queue them, free inline.
    // alaska_hfree_dec_children handles the huge case (ptr is the raw backing base), so the
    // huge object's handle-typed fields are still dec'd before its backing is freed -- the
    // scan just runs on the freeing thread, not the barrier (huge objects are too big to sit
    // in the queue).
    if (unlikely(m == nullptr)) {
      // H4: apply our own pending increments before decrementing this aggregate's children,
      // else a deferred inc to one of those children could be undercounted into a premature
      // free. We hold this->lock and it is the same thread, so the drain is race-free. A
      // no-op when deferral is off / the log is empty.
      this->drain_inc();
      if (&alaska_hfree_dec_children) alaska_hfree_dec_children(handle);
      this->hfree(handle);
      return;
    }
    // Lenient skip for an already-freed handle. (Double free of a not-yet-drained handle is
    // UB, as for malloc; this only catches the easy is_free() case.)
    if (unlikely(m->is_free())) return;

    // Take the handle out of the GC's view immediately (mirrors ThreadCache::hfree).
#if ALASKA_ENABLE_CYCLE_COLLECTION
    this->runtime.cycle_collector.forget(m);
    if (m->is_on_nullcount() && &alaska_nullcount_forget) alaska_nullcount_forget(handle);
#endif

    // Large (but non-huge) objects also bypass the queue, to bound resident memory.
    size_t size = this->get_size(handle);
    if (size >= kDeferredHugeBytes) {
      this->drain_inc();  // H4: apply our pending increments before dec-on-free (see the huge bypass above).
      if (&alaska_hfree_dec_children) alaska_hfree_dec_children(handle);
#if ALASKA_ENABLE_DEFER_RC
      this->hfree_quarantined(handle);  // a log may still hold a decrement for it
#else
      this->hfree(handle);
#endif
      return;
    }

    // RECORD mode (B): decide WHAT to decrement now, while `handle` is still coherent and no
    // allocation has reused a just-freed sibling's slot. The is_live_handle check MUST happen
    // here, not at drain: a child freed earlier in this same burst is still queued (its slot
    // reserved), so it reads back live and is recorded; one already drained reads back
    // null-backing and is correctly skipped. Because the whole queue drains atomically, a
    // recorded child cannot be recycled+reused before its dec is replayed -- so no quarantine
    // is needed. (drain_deferred replays alaska_dec_refcount over these.)
    if (defer_record_enabled()) {
      void **words = (void **)m->get_pointer();
#if ALASKA_REFCOUNT_FREE_TYPED
      // The typed free, as alaska_hfree_dec_children: only the words the object's type marks,
      // over the size asked for; an untyped object's none.
      if (words != nullptr) {
        unsigned long long t0 = alaska_typed_timing() ? alaska_typed_now() : 0;
        const alaska_type_layout *l = &alaska_typed_layout_of ? alaska_typed_layout_of(words) : nullptr;
        if (l == nullptr) {
          if (&alaska_typed_free_untyped) alaska_typed_free_untyped();
        } else {
          if (&alaska_typed_free_typed) alaska_typed_free_typed();
          // A handle's object is in a page, never huge (those bypass the queue above).
          auto *page = this->runtime.heap.pt.get_unaligned(words);
          ALASKA_ASSERT(page != nullptr, "a queued handle's object is in a heap page");
          size_t bytes = page->requested_size_of(words);
          auto held = [&](size_t i) {
            return words[i] != nullptr &&
                   this->runtime.handle_table.is_live_handle(alaska::Mapping::from_handle_safe(words[i]));
          };
          alaska::for_each_pointer_word(*l, bytes, [&](size_t i) {
            if (held(i)) deferred_child_decs.push(words[i]);
          });
          alaska::warn_past_type(*l, bytes, 0, bytes / 8, held);
        }
        if (t0) alaska_typed_time(ALASKA_TYPED_TIME_RECORD, alaska_typed_now() - t0);
      }
#else
      if (words != nullptr) {
        size_t n = size / sizeof(void *);
        for (size_t i = 0; i < n; i++) {
          void *w = words[i];
          if (w == nullptr) continue;
          alaska::Mapping *cm = alaska::Mapping::from_handle_safe(w);
          if (this->runtime.handle_table.is_live_handle(cm)) deferred_child_decs.push(w);
        }
      }
#endif
      // `words` is `handle`'s raw backing. This runs under this->lock (a barrier blocks acquiring
      // it), so it is barrier-safe today; keep `handle` pinned as defense-in-depth all the same.
      ALASKA_KEEP_HANDLE_ALIVE(handle);
    }

#if ALASKA_REFCOUNT_FREE_TYPED
    // Else the drain scans it, where a type not known yet cannot be asked for: now, then.
    if (!defer_record_enabled() && &alaska_typed_layout_of) {
      alaska_typed_layout_of(m->get_pointer());
      ALASKA_KEEP_HANDLE_ALIVE(handle);
    }
#endif

    deferred_frees.push(handle);
    deferred_bytes += size;

    // Backpressure: on exceeding either cap, drain this thread's whole queue inline now.
    // That is just today's behaviour batched -- safe because we hold this->lock and every
    // entry was freed by this thread.
    if ((size_t)deferred_frees.size() >= kDeferredMaxCount || deferred_bytes >= kDeferredMaxBytes) {
      // Apply this thread's pending increments BEFORE draining the free queue, exactly as the
      // barrier does (init.cpp: drain_inc -> drain_deferred) and as the inline dec-on-free bypass
      // does (halloc.cpp). Otherwise this inline drain dec-on-frees + recycles slots while stale
      // inc-log entries for those handles remain; the next barrier's drain_inc then applies them to
      // a recycled/free-listed slot (the HandleSlab::alloc free-list corruption). Draining here
      // empties the log (head->0) so no entry outlives the slot it targets. We hold this->lock.
      // Logged decrements, ours and the ones this drain makes, wait for the barrier: no slot
      // freed here is reused before it (the quarantine), and drain_dec skips one not live.
      this->drain_inc();
      this->drain_deferred(/*outside_barrier=*/true);
    }
  }

  // Drain every queued handle: decrement its children then free its backing. The mapping
  // SLOT is NOT recycled here -- hfree_impl(quarantine_slot=true) parks it in the quarantine
  // so a still-queued parent's stale child word cannot alias a reused slot (see hfree_impl
  // and quarantine_rotate). Re-checks is_free() so a handle already reclaimed elsewhere is
  // skipped (keeps the drain idempotent w.r.t. reclaim_dead_handles). CALLER MUST HOLD
  // this->lock -- the barrier holds all tc locks via lock_all_thread_caches(); the inline
  // overflow path above already holds it.
  void ThreadCache::drain_deferred(bool outside_barrier) {
    if (defer_record_enabled()) {
      // RECORD mode (B): replay the child decrements captured at enqueue -- no re-read of any
      // parent's memory, so a freed child's slot recycling can never turn a drain-time scan
      // into a dec of a reused slot's new occupant. Decrement BEFORE freeing: a recorded child
      // may itself be one of the parents freed below, and recycling its slot first would make
      // the next dec a free-list-link CAS corruption. The barrier applies pending increments
      // (drain_inc) before this runs, so every recorded child is back at full count first.
      for (auto *c : deferred_child_decs) {
        if (&alaska_dec_refcount) alaska_dec_refcount(c);
      }
      deferred_child_decs.clear_with_capacity();
      for (auto *h : deferred_frees) {
        alaska::Mapping *m = alaska::Mapping::from_handle_safe(h);
        if (m != nullptr && m->is_free()) continue;  // already reclaimed elsewhere; drop
        // In a barrier, recycle the slot immediately (unless still stored, see hfree_impl): every
        // queue drains in it, so every decrement recorded for this handle is replayed before
        // anything allocates again.
        // Outside one, another thread's queue may still hold such a decrement (its parent
        // was freed there first): the slot is quarantined (no longer live, so that decrement
        // lands nowhere) until quarantine_rotate releases it, after barriers have drained every queue.
        // allow_reuse=false: this is a deferred drain -- the synchronous reuse-cache stash would
        // leave the backing in limbo for the compaction pass that runs later in this same barrier
        // (see hfree_impl), so free + put it for real instead.
        this->hfree_impl(h, /*quarantine_slot=*/outside_barrier, /*allow_reuse=*/false);
      }
      deferred_frees.clear_with_capacity();
      deferred_bytes = 0;
      // Barriers that keep failing leave these slots in the quarantine: said once, and only
      // after one has failed since the last rotation (a fast free loop fills it between two).
      static constexpr size_t kQuarantineWarn = 1 << 20;
      static int said = 0;
      if ((size_t)quarantine_cur.size() >= kQuarantineWarn &&
          this->runtime.barrier_manager->failed_count != quarantine_fails &&
          !__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
        fprintf(stderr,
            "alaska: over %zu freed handle slots wait for a barrier to reuse them, and none has "
            "drained the free queues: they are memory the program cannot have back. Fix: find "
            "what keeps barriers from completing (a thread that does not stop for one)\n",
            kQuarantineWarn);
      return;
    }

    // LEGACY mode (A, default): re-read each parent's children at drain and quarantine slots.
    for (auto *h : deferred_frees) {
      alaska::Mapping *m = alaska::Mapping::from_handle_safe(h);
      if (m != nullptr && m->is_free()) continue;  // already reclaimed; drop
      if (&alaska_hfree_dec_children) alaska_hfree_dec_children(h);
      this->hfree_impl(h, /*quarantine_slot=*/true);
    }
    deferred_frees.clear_with_capacity();
    deferred_bytes = 0;
  }

  // Roll the deferred-drain handle-slot quarantine forward by one barrier epoch. Releases
  // the slots withheld a full epoch ago (quarantine_prev) back to the allocatable pool, then
  // promotes this epoch's withheld slots (quarantine_cur) into quarantine_prev. MUST run once
  // per barrier AFTER every thread's deferred queue has drained (see barrier_thread_func):
  // draining first guarantees any parent whose stale child word references a slot still in
  // quarantine_prev has already run its dec-on-free and skipped that null-backing slot, so
  // the slot is safe to recycle now. Two generations cover a free-burst that straddles a
  // barrier. CALLER MUST HOLD this->lock (the barrier holds all tc locks).
  void ThreadCache::quarantine_rotate(void) {
    for (auto *m : quarantine_prev)
      this->runtime.handle_table.put(m, this);
    quarantine_prev.clear_with_capacity();
    for (auto *m : quarantine_cur)
      quarantine_prev.push(m);
    quarantine_cur.clear_with_capacity();
    quarantine_fails = this->runtime.barrier_manager->failed_count;
  }

  // Apply this thread's deferred increments (see ThreadCache::defer_inc) in FIFO order. CALLER
  // MUST HOLD this->lock. At the barrier this runs world-stopped and MUST precede drain_deferred /
  // reclaim (the INV-LIVE linchpin: a child with a pending inc must be back at full count before
  // any dec-on-free or free decision reads it). On the freeing thread it runs before an inline
  // dec-on-free bypass, under that thread's own lock.
  //
  // FIFO, not sorted: address-sorting + coalescing the log was measured to LOSE -- the radix sort
  // cost more than the locality it recovered, because the batched apply is already memory-level-
  // parallelism bound -- so that path was dropped. The cache probe fires HERE (not in
  // add_refcount), modeling the apply-site access pattern.
  void ThreadCache::drain_inc(void) {
    uint32_t n = inc_log_head;
    if (n == 0) return;
#if ALASKA_ENABLE_EVENT_COUNTERS
    alaska::events::rc_observe_hwm(n);
#endif
    for (uint32_t i = 0; i < n; i++) {
      alaska::Mapping *m = inc_log[i];
#if ALASKA_ENABLE_CACHE_PROBE
      alaska::events::probe_mapping_line((uintptr_t)m);
#endif
      int new_count = m->add_refcount(1);
#if ALASKA_ENABLE_CYCLE_COLLECTION
      // A decrement made eagerly (the decrement log full, or no thread cache yet) may have run
      // before an increment logged ahead of it. Put the GC's sets right as that decrement would
      // have left them in program order: brought back to 0 (the decrement wrapped the count),
      // the handle goes on the nullcount set; lifted off 0 (the decrement landed on 0, not
      // above), it leaves the set -- so the reclaim does not free a live handle -- and becomes a
      // cycle candidate. In a barrier this takes a candidate shard's lock, which no parked
      // mutator holds (NoStop.h).
      if (new_count == 0) {
        if (&alaska_nullcount_add) alaska_nullcount_add(m->to_handle());
      } else if (m->is_on_nullcount()) {
        if (&alaska_inc_refcount_nullcount) alaska_inc_refcount_nullcount(m->to_handle());
        runtime.cycle_collector.register_candidate(m);
      }
#else
      (void)new_count;
#endif
#if ALASKA_ENABLE_EVENT_COUNTERS
      alaska::events::inc_refcount_event_n(1);
      alaska::events::rc_applied_event(1);
#endif
    }
    inc_log_head = 0;
  }

#if ALASKA_ENABLE_DEFER_RC
  // Apply this thread's deferred decrements (see ThreadCache::defer_dec) in FIFO order, each as
  // the eager decrement barrier would: the count, then the nullcount set at 0 or the cycle
  // candidates above it. CALLER MUST HOLD this->lock. At the barrier this runs world-stopped,
  // AFTER every thread's drain_inc -- so a count never dips below its references here -- and
  // before drain_deferred / reclaim, which then see the counts whole. A slot freed since its
  // decrement was logged is skipped: it is held back until the logs have drained (the deferred
  // drain's quarantine, hfree_quarantined), so it is not live, and the decrement is moot.
  void ThreadCache::drain_dec(void) {
    uint32_t n = dec_log_head;
    if (n == 0) return;
    for (uint32_t i = 0; i < n; i++) {
      alaska::Mapping *m = dec_log[i];
      if (!this->runtime.handle_table.is_live_handle(m)) continue;
      int new_count = m->dec_refcount();
#if ALASKA_ENABLE_CYCLE_COLLECTION
      if (&alaska_dec_refcount_slow) alaska_dec_refcount_slow(m->to_handle(), new_count);
#else
      (void)new_count;
#endif
#if ALASKA_ENABLE_EVENT_COUNTERS
      alaska::events::rc_dec_applied_event(1);
#endif
    }
    dec_log_head = 0;
  }
#endif
#endif  // ALASKA_ENABLE_REFCOUNT


  size_t ThreadCache::get_size(void *handle) {
    alaska::Mapping *m = alaska::Mapping::from_handle_safe(handle);
    if (m == nullptr) {
      return this->runtime.heap.huge_allocator.size_of(handle);
    }

    if (m->is_free()) return 0;
    void *ptr = m->get_pointer();
    auto *page = this->runtime.heap.pt.get_unaligned(ptr);
    if (page == nullptr) return this->runtime.heap.huge_allocator.size_of(ptr);
    return page->size_of(ptr);
  }

  size_t ThreadCache::usable_size(void *handle) {
    alaska::Mapping *m = alaska::Mapping::from_handle_safe(handle);
    if (m == nullptr || m->is_free()) return get_size(handle);
    void *ptr = m->get_pointer();
    auto *page = this->runtime.heap.pt.get_unaligned(ptr);
    if (page == nullptr) return this->runtime.heap.huge_allocator.size_of(ptr);
    // The slot ends in the liballocs reserve, which is not the program's. A huge
    // object's size leaves it out already.
    return page->size_of(ptr) - ALASKA_LIBALLOCS_INSERT_RESERVE;
  }

  Mapping *ThreadCache::new_mapping(void) {
    // No slab if the table was full when this thread cache was made.
    auto m = handle_slab != nullptr ? handle_slab->alloc() : nullptr;

    if (unlikely(m == NULL)) {
      auto new_handle_slab = runtime.handle_table.new_slab(this);
      if (unlikely(new_handle_slab == nullptr)) return nullptr;  // the table is full: keep this slab
      if (this->handle_slab != nullptr) this->handle_slab->set_owner(NULL);
      this->handle_slab = new_handle_slab;
      // This BETTER work!
      m = handle_slab->alloc();
    }

    // Handle 0 is disallowed on yukon hardware because it cannot be invalidated
    // Also, 10 is cursed so we skip it too
    auto hid = m->handle_id();
    if (unlikely(hid == 0 || hid == 10)) {
      return new_mapping();
    }

    return m;
  }


  bool ThreadCache::localize(void *handle, uint64_t epoch) {
    alaska::Mapping *m = alaska::Mapping::from_handle_safe(handle);
    if (unlikely(m == nullptr)) {
      return false;
    }

    return localize(*m, epoch);
  }


  bool ThreadCache::localize(alaska::Mapping &m, uint64_t epoch) {
    if (m.is_pinned() or m.is_free()) return false;

    void *ptr = m.get_pointer();
    auto *source_page = this->runtime.heap.pt.get_unaligned(ptr);

    // Validate that we can indeed move this object from the page.
    if (source_page == nullptr or not source_page->should_localize_from(epoch)) return false;

    // Ask the page for the size of the pointer
    auto size = source_page->size_of(ptr);

    // Arbitrarially block objects larger than 512 from being moved.
    if (size > 512) return false;

    if (locality_page == nullptr or locality_page->available() < size * 2) {
      auto *lp = new_locality_page(size + 32);
      if (lp == nullptr) return false;  // the heap is full: the object stays
      locality_page = lp;
    }

    // If we are moving an object within the locality page, don't.
    if (unlikely(source_page == locality_page)) return false;

    uint8_t pad = size - ALASKA_LIBALLOCS_INSERT_RESERVE - source_page->requested_size_of(ptr);
    void *d = locality_page->alloc(m, size, pad);
    locality_page->last_localization_epoch = epoch;
    memcpy(d, ptr, size);
    memset(ptr, 0xFA, size);

    // TODO: invalidate!
    m.set_pointer(d);
    source_page->release_remote(m, ptr);

    return true;
  }

}  // namespace alaska
