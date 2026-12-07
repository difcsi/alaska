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

#include <alaska/core/ThreadCache.hpp>
#include <alaska/util/Logger.hpp>
#include <alaska/core/Runtime.hpp>
#include <alaska/heaps/SizeClass.hpp>
#include <alaska/alaska.hpp>
#include "alaska/heaps/Heap.hpp"
#include "alaska/heaps/HeapPage.hpp"
#include <alaska/util/utils.h>
#include <alaska/util/lphash_set.h>
#include <alaska/heaps/HugeAllocator.hpp>
#if ALASKA_ENABLE_CYCLE_COLLECTION
#include <alaska/handles/gc_bitmaps.hpp>
#endif

#include <errno.h>
#include <execinfo.h>
#include <dlfcn.h>


// glibc's own entry points. In the LD_PRELOAD mode, ::free and ::realloc are
// Alaska's overrides, so foreign pointers must go to these instead.
extern "C" void __libc_free(void *ptr);
extern "C" void *__libc_realloc(void *ptr, size_t size);

// The refcount runtime is in rt/refcount.cpp, only in libalaska -- the reverse of
// the core->rt dependency -- so these are weak and every call is address-guarded.
#if ALASKA_ENABLE_REFCOUNT
// Drop the references an object held, on free. A no-op if ALASKA_NO_FREE_DEC is set.
extern "C" void alaska_hfree_dec_children(void *handle) __attribute__((weak));
// The decrement barrier: drain_deferred replays the decs recorded at enqueue.
extern "C" void alaska_dec_refcount(void *handle) __attribute__((weak));
#endif

#if ALASKA_ENABLE_DEFER_RC
#include <sys/mman.h>
#include <unistd.h>
#endif


namespace alaska {

#if ALASKA_ENABLE_CYCLE_COLLECTION
  // Drop a freed handle from the zero-refcount nullcount set (rt/refcount.cpp's
  // alaska_nullcount_forget, done here: the set is in the core). Gated on the hint.
  static inline void nullcount_forget(alaska::Mapping *m) {
    if (!m->is_on_nullcount()) return;
    alaska::gc::nullcount_bm_clear(m);
    m->set_on_nullcount(false);
  }
#endif

  // A foreign pointer comes from glibc's malloc, not from Alaska: for example
  // the result of vasprintf, or of memalign in the LD_PRELOAD mode.
  static size_t foreign_usable_size(void *ptr) {
    using UsableSizeFn = size_t (*)(void *);
    // glibc has no __libc_ name for malloc_usable_size. RTLD_NEXT skips the
    // LD_PRELOAD override.
    static UsableSizeFn libc_usable_size = nullptr;
    auto fn = __atomic_load_n(&libc_usable_size, __ATOMIC_RELAXED);
    if (fn == nullptr) {
      fn = (UsableSizeFn)dlsym(RTLD_NEXT, "malloc_usable_size");
      ALASKA_ASSERT(fn != nullptr, "could not find glibc's malloc_usable_size");
      __atomic_store_n(&libc_usable_size, fn, __ATOMIC_RELAXED);
    }
    return fn(ptr);
  }

#if ALASKA_ENABLE_DEFER_RC
  // Entries in each thread's increment log: ALASKA_INC_LOG_CAP, read once at load
  // (before alaska_init makes the main thread's cache). 4M entries, 32 MiB of
  // address space per thread, touched only as far as a barrier period fills it.
  static size_t inc_log_entries = 1UL << 22;
  __attribute__((constructor(101))) static void read_inc_log_cap(void) {
    const char *e = getenv("ALASKA_INC_LOG_CAP");
    long v = e != nullptr ? atol(e) : 0;
    if (v > 0) inc_log_entries = (size_t)v;
  }
#endif

#if ALASKA_ENABLE_REUSE_CACHE
  // ALASKA_NO_REUSE_CACHE, read once at load: free every handle at once, keep none
  // for reuse (a diagnostic).
  static bool reuse_cache_on = true;
  // Priority 101, as its siblings: before alaska_init (102) allocates.
  __attribute__((constructor(101))) static void read_reuse_cache_switch(void) {
    if (getenv("ALASKA_NO_REUSE_CACHE") == nullptr) return;
    reuse_cache_on = false;
    fprintf(stderr,
        "alaska: ALASKA_NO_REUSE_CACHE is set: freed handles are never kept for reuse (a "
        "diagnostic); unset it to reuse them\n");
  }
#endif

  ThreadCache::ThreadCache(int id, alaska::Runtime &rt)
      : id(id)
      , runtime(rt) {
    for (size_class_t i = 0; i < alaska::num_size_classes; i++) {
      bins[i].active = nullptr;
      bins[i].rest = LIST_HEAD_INIT(bins[i].rest);
    }
    this->current_slab = runtime.handle_table.fresh_slab();
#if ALASKA_ENABLE_DEFER_RC
    // Unmapped, the log stays at capacity 0: every increment is eager (and says so).
    void *log = mmap(NULL, inc_log_entries * sizeof(alaska::Mapping *), PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (log != MAP_FAILED) {
      inc_log = (alaska::Mapping **)log;
      inc_log_cap = inc_log_entries;
    }
#endif
  }

  ThreadCache::~ThreadCache() {
#if ALASKA_ENABLE_DEFER_RC
    // del_threadcache drained it.
    if (inc_log != nullptr) munmap(inc_log, inc_log_cap * sizeof(alaska::Mapping *));
#endif
    for (size_class_t i = 0; i < alaska::num_size_classes; i++) {
      if (bins[i].active) {
        list_del_init(&bins[i].active->tc_list);
        runtime.heap.put_page(bins[i].active);
        bins[i].active = nullptr;
      }
      SizedPage *entry, *temp;
      list_for_each_entry_safe(entry, temp, &bins[i].rest, tc_list) {
        list_del_init(&entry->tc_list);
        runtime.heap.put_page(entry);
      }
    }
  }




  SizedPage *ThreadCache::rotate_sized_page(int cls) {
    auto &bin = bins[cls];

    // Step 1: Try to recover space on the active page via remote frees.
    if (bin.active != nullptr) {
      auto &fl = bin.active->get_freelist();
      fl.swap();
      if (fl.has_local_free() || bin.active->num_free_in_bump_allocator() > 0) {
        return bin.active;
      }
      // Active is truly full — park it in rest.
      list_add(&bin.active->tc_list, &bin.rest);
      bin.active = nullptr;
    }

    // Step 2: Scan rest for a page that has free space (check remote frees too).
    SizedPage *entry, *temp;
    list_for_each_entry_safe(entry, temp, &bin.rest, tc_list) {
      auto &fl = entry->get_freelist();
      fl.swap();
      if (fl.has_local_free() || entry->num_free_in_bump_allocator() > 0) {
        list_del_init(&entry->tc_list);
        bin.active = entry;
        runtime.heap.reset_age(*entry);
        return bin.active;
      }
    }

    // Step 3: All locally held pages are exhausted. Fetch a fresh one from global.
    heap_churn++;
    auto *fresh = runtime.heap.get_sizedpage(alaska::class_to_size(cls), this);
    ALASKA_ASSERT(fresh->available() > 0, "Fresh page must have space");
    bin.active = fresh;
    runtime.heap.reset_age(*fresh);
    return bin.active;
  }





  void ThreadCache::maybe_collect(size_t size) {
    if (++this->generic_count >= 100) {
      this->generic_collect_count += this->generic_count;
      this->generic_count = 0;
      constexpr long generic_collect = 10'000;
      if (this->generic_collect_count >= generic_collect) {
        FTR_SCOPE("HeapCollect");
        this->generic_collect_count = 0;
        int sc = alaska::size_to_class(size);
        runtime.heap.collect(this, sc);
      }
    }
  }


  alaska::ObjectHeader *ThreadCache::allocate_object(size_t size, alaska::Mapping &m) {
    // This code has been optimized to carefully control the number of branches,
    // and loads, in the hot path. Edit this with great care.
    int cls = alaska::size_to_class(size);

    // Grab the sized page for this size class.
    alaska::SizedPage *sp = bins[cls].active;

    // The sized page must not be null.
    if (sp != nullptr) {
      // Grab the free list.
      auto &spfl = sp->get_freelist();
      // Peek at the handle table and size page free lists.
      auto *d = TC_ALIGNED(spfl.peek());
      if (d != nullptr) {
        // Pop the free list and use that slot for our allocation.
        spfl.pop_unchecked(d);
        // Setup the handle table mapping.
        auto *header = &d->header;
        header->set_mapping(&m);
        // Store the rounded size (from size class), not the requested size.
        // This ensures ObjectIterator uses correct offsets when walking objects.
        size_t rounded_size = alaska::class_to_size(cls);
        header->set_object_size(rounded_size);
        m.set_pointer(header->data());

        // Encode and return the handle
        return header;
      }
    }


    return allocate_object_generic(size, m);
  }

  __attribute__((noinline)) alaska::ObjectHeader *ThreadCache::allocate_object_generic(
      size_t size, alaska::Mapping &m) {
    auto *header = allocate_object_unmapped(size, m);
    if (unlikely(header == nullptr)) return NULL;

    m.set_pointer(header->data());

    return header;
  }


  alaska::ObjectHeader *ThreadCache::allocate_object_unmapped(size_t size, alaska::Mapping &m) {
    int cls = alaska::size_to_class(size);
    if (cls == 0) return NULL;

    void *ptr;
    SizedPage *page = bins[cls].active;

    if (unlikely(page == nullptr)) page = rotate_sized_page(cls);
    ptr = TC_ALIGNED(page->alloc(m, size));
    if (unlikely(ptr == nullptr)) {
      page = rotate_sized_page(cls);
      ptr = TC_ALIGNED(page->alloc(m, size));
    }

    if (unlikely(ptr == nullptr)) {
      return NULL;
    }

    return alaska::ObjectHeader::from(ptr);
  }



  __attribute__((noinline)) void *ThreadCache::halloc_generic_empty_ht(size_t size) {
    return halloc_generic(size, *new_mapping_generic());
  }


  // noinline
  __attribute__((noinline)) void *ThreadCache::halloc_generic(size_t size, alaska::Mapping &m) {
    FTR_SCOPE("HallocGeneric");
    // Now, if we are being called here, it means either we are
    // allocating a large object (size>1024) or one of the following
    // checks failed in ::halloc.
    // A request for no bytes gets an object, as from glibc's malloc: a real
    // handle, distinct from every other. (Class 0 never has a page, so size 0
    // always lands here.)
    if (unlikely(size == 0)) size = 1;
    void *result = nullptr;

    maybe_collect(size);

    ALASKA_ASSERT(size < alaska::max_large_size,
                  "HallocGeneric should only be called for small allocations");

    if (likely(size >= alaska::max_large_size)) {
      result = runtime.huge_allocator.alloc(size);
    } else {
      int cls = alaska::size_to_class(size);
      if (cls == 0) return NULL;

      void *ptr;
      SizedPage *page = bins[cls].active;

      if (unlikely(page == nullptr)) page = rotate_sized_page(cls);
      ptr = TC_ALIGNED(page->alloc(m, size));
      if (unlikely(ptr == nullptr)) {
        page = rotate_sized_page(cls);
        ptr = TC_ALIGNED(page->alloc(m, size));
      }

      if (unlikely(ptr == nullptr)) {
        // Still OOM — return the handle slot we grabbed so it isn't lost.
        free_mapping(&m);
        return NULL;
      }

      m.set_pointer(ptr);

      result = m.to_handle(0);
    }

    return result;
  }



  // A size the insert reserve would wrap: too big, not the wrapped small one.
  static inline bool reserve_wraps(size_t size) {
    return alaska::insert_reserve && size > SIZE_MAX - alaska::insert_reserve;
  }

  LTO_INLINE void *ThreadCache::halloc(size_t size) {
    FTR_SCOPE("Halloc");
    // Room for liballocs' insert at the end (0 unless the build reserves it).
    if (unlikely(reserve_wraps(size))) {
      errno = ENOMEM;
      return NULL;
    }
    size += alaska::insert_reserve;

    if (unlikely(size >= alaska::max_large_size)) {
#if ALASKA_ENABLE_EVENT_COUNTERS
      if (size < 0x10000) alaska::events::mid_size_event();
#endif
      return runtime.huge_allocator.alloc(size);
    }

#if ALASKA_ENABLE_REUSE_CACHE
    if (reuse_cache[alaska::size_to_class(size)].m != nullptr) {
      void *h = reuse(alaska::size_to_class(size));
      if (h != nullptr) return h;
    }
#endif


    // Allocate a mapping. This *must* succeed (it is an error to return null).
    // auto *mapping = new_mapping();
    auto slab = this->current_slab;
    auto &htfl = slab->get_freelist();
    auto *mp = TC_ALIGNED(htfl.peek());
    if (unlikely(mp == nullptr)) {
      return halloc_generic_empty_ht(size);
    }


    htfl.pop_unchecked(mp);
    auto *mapping = (alaska::Mapping *)mp;
    alaska::SizedPage *sp = bins[alaska::size_to_class(size)].active;

    // The sized page must not be null.
    if (sp == nullptr) {
      return halloc_generic(size, *mapping);
    }


    // Grab the free list.
    auto &spfl = sp->get_freelist();
    // Peek at the handle table and size page free lists.
    auto *d = TC_ALIGNED(spfl.peek());

    if (d == nullptr) {
      return halloc_generic(size, *mapping);
    }
    // Pop the free list and use that slot for our allocation.
    spfl.pop_unchecked(d);
    // Setup the handle table mapping.
    auto *header = &d->header;
    // Store the rounded size (from size class), not the requested size.
    // This ensures ObjectIterator uses correct offsets when walking objects.
    int cls = alaska::size_to_class(size);
    size_t rounded_size = alaska::class_to_size(cls);
    header->reset(*mapping, rounded_size);
    mapping->set_pointer(header->data());

    // // Start off tracing the object in the trace queue.
    // mapping->set_access_traced(true);

    // Encode and return the handle
    return mapping->to_handle(0);
  }




  LTO_INLINE void *ThreadCache::hrealloc(void *handle, size_t new_size) {
    if (handle == nullptr) return halloc(new_size);

    // TODO: There is a race here... I think its okay, as a realloc really should
    // be treated like a UAF, and ideally another thread would not access the handle
    // while it is being reallocated.
    alaska::Mapping *m = alaska::Mapping::from_handle_safe(handle);
    if (unlikely(m == nullptr && !runtime.huge_allocator.owns(handle))) {
      return __libc_realloc(handle, new_size);
    }
#ifdef ALASKA_SWAP_SUPPORT
    if (m != nullptr && m->is_swapped_out()) {
      auto *swap = runtime.get_swap_space();
      if (swap == nullptr || !swap->handle_fault(m, this)) return nullptr;
    }
#endif

    // As alaska::hrealloc: realloc(handle, 0) is free(handle).
    if (unlikely(new_size == 0)) {
      this->hfree(handle);
      return nullptr;
    }

    if (unlikely(reserve_wraps(new_size))) {
      errno = ENOMEM;
      return nullptr;
    }
    // liballocs' insert ends the object and is not the caller's: copy only what
    // the caller could use, and size the new object for the insert too.
    auto original_size = this->get_size(handle) - alaska::insert_reserve;
    size_t new_slot = new_size + alaska::insert_reserve;
    // alaska::printf("ThreadCache::hrealloc: handle=%p, sz %zu -> %zu (%d -> %d)\n", handle,
    //                original_size, new_size, alaska::size_to_class(original_size),
    //                alaska::size_to_class(new_size));

    // We should copy the minimum of the two sizes between the allocations.
    size_t copy_size = original_size > new_size ? new_size : original_size;

    // handle -> handle: the handle stays, and its mapping is re-pointed at a new
    // object (refcount and pin bits survive set_pointer). Copy, re-point, then
    // free the old object, so the mapping never names freed memory.
    if (m != nullptr && !alaska::should_be_huge_object(new_slot)) {
      // Still fits the object's size class: nothing to move.
      if (alaska::class_to_size(alaska::size_to_class(new_slot)) ==
          original_size + alaska::insert_reserve)
        return handle;

      void *old_data = m->get_pointer();
      auto *header = this->allocate_object_unmapped(new_slot, *m);
      if (unlikely(header == nullptr)) return nullptr;
      memcpy(header->data(), old_data, copy_size);
#if ALASKA_ENABLE_REFCOUNT
      // dec-on-free scans the whole slot: no stale handle past the copy.
      memset((char *)header->data() + copy_size, 0, header->object_size() - copy_size);
#endif
      // main-rc 7d0710b3: liballocs' insert goes to the end of the new object,
      // where liballocs reads it, not to new_size.
      if (alaska::insert_reserve)
        memcpy((char *)header->data() + header->object_size() - alaska::insert_reserve,
               (char *)old_data + original_size, alaska::insert_reserve);
      m->set_pointer(header->data());
      this->free_object(*m, old_data);
      return handle;
    }

    // handle -> huge, huge -> huge, huge -> handle: a new value, and the old one
    // is freed (a handle through hfree, so it is released as any other).
    void *new_handle = this->halloc(new_size);
    if (unlikely(new_handle == nullptr)) return nullptr;

    handle_memcpy(new_handle, handle, copy_size);
#if ALASKA_ENABLE_REFCOUNT
    // Only a handle object needs it: raw memory is handed out zero.
    if (auto *nm = alaska::Mapping::from_handle_safe(new_handle))
      memset((char *)nm->get_pointer() + copy_size, 0, this->get_size(new_handle) - copy_size);
#endif

#if ALASKA_ENABLE_REFCOUNT
    // dev-rc: the old handle's slot waits for the next drain: a parent queued for
    // deferred dec-on-free may have recorded it, and that dec must not land on the
    // slot handed out again. Its children moved to the new value, so none recorded.
    if (m != nullptr) {
      this->defer_free_moved(handle);
      return new_handle;
    }
#endif
    this->hfree(handle);

    return new_handle;
  }



  LTO_INLINE void ThreadCache::free_object(alaska::Mapping &m, void *ptr) {
    auto *heap_page = FTR_EXPR("GetPage", alaska::Heap::get_page(ptr));
    bool heap_owned = FTR_EXPR("ChkOwner", heap_page->is_owned_by(this));

    // Now the slow path.
    if (likely(heap_owned)) {
      FTR_SCOPE("LocalFree");
      heap_page->release_local(m, ptr);
    } else {
      FTR_SCOPE("RemoteFree");
      heap_page->release_remote(m, ptr);
    }
  }



  LTO_INLINE void ThreadCache::hfree(void *handle, bool allow_reuse) {
    FTR_SCOPE("hfree");
    alaska::Mapping *m = FTR_EXPR("GetMapping", alaska::Mapping::from_handle_safe(handle));

    // The first case in hfree is handling huge allocations.
    // These allocations are not tracked in the handle table, so we
    // need to handle them by calling out to the huge allocator.
    // This is behind an unlikely check because it is expected that these
    // are relatively rare.

    if (unlikely(m == nullptr)) {
      FTR_SCOPE("NonHandle");
      if (!runtime.huge_allocator.free(handle)) __libc_free(handle);
      return;
    }

    auto *handle_slab = FTR_EXPR("GetSlab", this->runtime.handle_table.get_slab(m));
#if ALASKA_ENABLE_REFCOUNT
    // Said once, to stderr through write(2) (a barrier's drain may free with the
    // world stopped): a count over 1 at a free is legitimate (words the passes do
    // not count, a count that wrapped), and every one of them flooded stdout.
    if (unlikely(m->get_refcount() > 1)) {
      static int said = 0;
      if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) {
        char msg[160];
        int n = snprintf(msg, sizeof(msg),
            "alaska: handle %p was freed with refcount %lu (> 1): a reference may outlive "
            "it; said once\n",
            handle, (unsigned long)m->get_refcount());
        if (n > 0) (void)!write(STDERR_FILENO, msg, n);
      }
    }
#endif
#if ALASKA_ENABLE_CYCLE_COLLECTION
    // Drop this handle from the cycle collector before its slot can be recycled,
    // so a later collection never traces a stale/reused mapping.
    this->runtime.cycle_collector.forget(m);
    // Likewise drop it from the zero-refcount nullcount set: a reused slot must not
    // inherit a stale "on nullcount" entry and be wrongly reclaimed. Gated on the
    // per-Mapping hint.
    nullcount_forget(m);
#endif
#ifdef ALASKA_SWAP_SUPPORT
    if (unlikely(m->is_swapped_out())) {
      auto *swap = runtime.get_swap_space();
      if (swap != nullptr) {
        swap->discard(m);
      }
      FTR_SCOPE("HandleSlabFree");
      handle_slab->free(m);
      return;
    }
#endif

#if ALASKA_ENABLE_REUSE_CACHE
    if (allow_reuse && stash(m, m->get_pointer())) return;
#else
    (void)allow_reuse;
#endif

    // --- Free the data allocation --- //
    this->free_object(*m, m->get_pointer());

    // Return the handle to the slab. Only the thread allocating from a slab pops
    // its local list, non-atomically: any other thread (another mutator, or the
    // barrier freeing for a stopped one) pushes to the remote list.
    FTR_SCOPE("HandleSlabFree");
    if (likely(handle_slab == this->current_slab)) {
      handle_slab->free(m);
    } else {
      handle_slab->free_remote(m);
    }
    return;
  }

#if ALASKA_ENABLE_REUSE_CACHE
  // Keep a handle hfree is freeing, if it is uniquely owned and its object is on
  // its class's active page, and the class's entry is free. hfree has taken it out
  // of the GC's sets already.
  LTO_INLINE bool ThreadCache::stash(alaska::Mapping *m, void *ptr) {
    if (!reuse_cache_on) return false;
    if (m->get_refcount() > 1 || m->is_pinned() || m->is_on_nullcount()) return false;
    int cls = alaska::size_to_class(alaska::ObjectHeader::from(ptr)->object_size());
    alaska::SizedPage *page = bins[cls].active;
    if (page == nullptr || (alaska::HeapPage *)page != alaska::Heap::get_page(ptr)) return false;
    alaska::NoStopRegion ns;
    if (reuse_cache[cls].m != nullptr) return false;
    reuse_cache[cls] = ReuseEntry{m, ptr, page};
    return true;
  }

  // Hand out the class's kept handle as a new one: refcount 0, no flags, on no GC
  // set (a decrement may have put it on the zero-refcount set meanwhile). One that
  // the active page has moved on from is freed instead. Null: nothing reused.
  __attribute__((noinline)) void *ThreadCache::reuse(int cls) {
    ReuseEntry e;
    {
      alaska::NoStopRegion ns;
      e = reuse_cache[cls];
      if (e.m == nullptr) return nullptr;  // a barrier freed it
      reuse_cache[cls] = ReuseEntry{};
      if (e.page == bins[cls].active) {
#if ALASKA_ENABLE_CYCLE_COLLECTION
        nullcount_forget(e.m);
#endif
        e.m->reset();
        e.m->set_pointer(e.ptr);
        return e.m->to_handle(0);
      }
    }
    this->hfree(e.m->to_handle(0), /*allow_reuse=*/false);
    return nullptr;
  }

  void ThreadCache::flush_reuse_cache(ThreadCache &freer) {
    for (size_class_t cls = 0; cls < alaska::num_size_classes; cls++) {
      alaska::Mapping *m = reuse_cache[cls].m;
      if (m == nullptr) continue;
      reuse_cache[cls] = ReuseEntry{};
      freer.hfree(m->to_handle(0), /*allow_reuse=*/false);
    }
  }
#endif

#if ALASKA_ENABLE_REFCOUNT
  // Backpressure caps for deferred dec-on-free (see defer_free): how long freed
  // memory and handle slots may sit undrained.
  static constexpr size_t kDeferredMaxCount = 8192;
  static constexpr size_t kDeferredMaxBytes = 8 * 1024 * 1024;  // 8 MiB queued objects

  // Queue a program-freed handle: decide now, while the object is still coherent and
  // no allocation has reused a just-freed sibling's slot, which of its words to
  // decrement. A child freed earlier in this burst is still queued (its slot
  // reserved), so it reads back live and is recorded; the whole queue drains at
  // once, so a recorded child cannot be recycled before its dec is replayed.
  //
  // The handle leaves the GC's view now, as ThreadCache::hfree would take it out:
  // otherwise a queued handle at refcount 0 lingers in the nullcount set and is
  // reclaimed while it still sits in our queue -> double free.
  void ThreadCache::defer_free(void *handle) {
    ck::scoped_lock l(this->lock);
    defer_free_locked(handle);
  }

  void ThreadCache::defer_free_locked(void *handle) {
    alaska::Mapping *m = alaska::Mapping::from_handle_safe(handle);

    // dev-rc: a raw object is never queued (it can be huge); its children are
    // dropped and it is freed now.
    if (unlikely(m == nullptr)) {
#if ALASKA_ENABLE_DEFER_RC
      // Our own logged increments first: a child counted only in the log would
      // otherwise drop below its true count here.
      drain_inc_locked();
#endif
      if (&alaska_hfree_dec_children) alaska_hfree_dec_children(handle);
      this->hfree(handle);
      return;
    }
    // Lenient skip for an already-freed handle. (Double free of a not-yet-drained
    // handle is UB, as for malloc; this only catches the easy is_free() case.)
    if (unlikely(m->is_free())) return;

#if ALASKA_ENABLE_CYCLE_COLLECTION
    this->runtime.cycle_collector.forget(m);
    nullcount_forget(m);
#endif

    size_t size = this->get_size(handle);
    void **words = (void **)m->get_pointer();
    if (words != nullptr) {
      size_t n = size / sizeof(void *);
      for (size_t i = 0; i < n; i++) {
        void *w = words[i];
        if (w == nullptr) continue;
        alaska::Mapping *cm = alaska::Mapping::from_handle_safe(w);
        if (this->runtime.handle_table.is_live_handle(cm)) deferred_child_decs.push(w);
      }
    }

    deferred_frees.push(handle);
    deferred_bytes += size;
    backpressure_locked();
  }

  // Backpressure: past either cap, drain this thread's whole queue now, after its
  // logged increments, as the barrier does, but keep the slots for the barrier.
  void ThreadCache::backpressure_locked(void) {
    if ((size_t)deferred_frees.size() < kDeferredMaxCount && deferred_bytes < kDeferredMaxBytes)
      return;
#if ALASKA_ENABLE_DEFER_RC
    drain_inc_locked();
#endif
    this->drain_deferred_early_locked();
  }

  // A handle whose value hrealloc moved into a new object: queued like a free, so
  // its slot is not handed out before the queue drains, but with no child
  // decrements recorded, as the new object holds those children now.
  void ThreadCache::defer_free_moved(void *handle) {
    ck::scoped_lock l(this->lock);
    alaska::Mapping *m = alaska::Mapping::from_handle(handle);
#if ALASKA_ENABLE_CYCLE_COLLECTION
    this->runtime.cycle_collector.forget(m);
    nullcount_forget(m);
#endif
    deferred_frees.push(handle);
    deferred_bytes += this->get_size(handle);
    backpressure_locked();
  }

  // Replay the child decrements recorded at enqueue, then free every queued handle.
  // Decrement BEFORE freeing: a recorded child may itself be queued, and recycling
  // its slot first would make its dec a free-list-link CAS. Skips a handle already
  // freed elsewhere.
  void ThreadCache::drain_deferred(void) {
    ck::scoped_lock l(this->lock);
    drain_deferred_early_locked();
  }

  void ThreadCache::drain_deferred_locked(ThreadCache &freer) {
    for (auto *c : deferred_child_decs) {
      if (&alaska_dec_refcount) alaska_dec_refcount(c);
    }
    deferred_child_decs.clear_with_capacity();
    for (auto *h : deferred_frees) {
      alaska::Mapping *m = alaska::Mapping::from_handle_safe(h);
      if (m != nullptr && m->is_free()) continue;
      freer.hfree(h, /*allow_reuse=*/false);
    }
    deferred_frees.clear_with_capacity();
    deferred_bytes = 0;
    // Every queue drains in this barrier, and nothing allocates meanwhile: no
    // recorded decrement outlives it.
    for (auto *m : held_slots)
      freer.free_slot(m);
    held_slots.clear_with_capacity();
  }

  // Outside a barrier: another thread's queue may still hold a decrement recorded
  // for a handle queued here (its parent freed there first). The object goes now;
  // the slot is made not live at once, so that decrement, and any increment, lands
  // nowhere, and goes on its free list only at the next barrier's drain.
  void ThreadCache::drain_deferred_early_locked(void) {
    for (auto *c : deferred_child_decs) {
      if (&alaska_dec_refcount) alaska_dec_refcount(c);
    }
    deferred_child_decs.clear_with_capacity();
    for (auto *h : deferred_frees) {
      alaska::Mapping *m = alaska::Mapping::from_handle(h);
      if (m->is_free()) continue;
#if ALASKA_ENABLE_CYCLE_COLLECTION
      // As hfree: a decrement since the enqueue may have put it back on a set.
      this->runtime.cycle_collector.forget(m);
      nullcount_forget(m);
#endif
      void *ptr = m->get_pointer();
      m->set_next(nullptr);
      this->free_object(*m, ptr);
      held_slots.push(m);
    }
    deferred_frees.clear_with_capacity();
    deferred_bytes = 0;
    // No barrier has come for a long while (none runs: ALASKA_NO_BARRIER_THREAD,
    // or each fails, as while a thread blocks SIGUSR2): the slots pile up. Said once.
    static constexpr size_t kHeldSlotsWarn = 1 << 20;
    static int said = 0;
    if ((size_t)held_slots.size() >= kHeldSlotsWarn &&
        !__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
      fprintf(stderr,
          "alaska: over %zu freed handle slots wait for a barrier to reuse them, and none has "
          "run: they are memory the program cannot have back. Fix: let the barrier thread run "
          "(unset ALASKA_NO_BARRIER_THREAD), or call alaska_refcount_reclaim(); if a thread "
          "never stops for a barrier (it blocks SIGUSR2: see the \"did not stop for a "
          "barrier\" warning, which names it), no barrier completes until it does\n",
          kHeldSlotsWarn);
  }

  void ThreadCache::take_held_slots(ck::vec<alaska::Mapping *> &into) {
    ck::scoped_lock l(this->lock);
    for (auto *m : held_slots)
      into.push(m);
    held_slots.clear_with_capacity();
  }

  void ThreadCache::free_slot(alaska::Mapping *m) {
    auto *slab = this->runtime.handle_table.get_slab(m);
    if (slab == this->current_slab)
      slab->free(m);
    else
      slab->free_remote(m);
  }
#endif

#if ALASKA_ENABLE_DEFER_RC
  void ThreadCache::drain_inc(void) {
    ck::scoped_lock l(this->lock);
    drain_inc_locked();
  }

  // Apply the log in order. An entry whose handle was freed since is skipped (not
  // live); one whose slot was handed out again meanwhile gives the new handle the
  // stale +1, a leak, never a wrong free. (No slot is handed out again within a
  // barrier, nor, since drains outside one keep their slots, between two.)
  // Decrements were not deferred, so one may have run before an increment it
  // follows in eager order, and the GC's sets are put right here: an increment
  // that brings a handle back to 0 (the decrement wrapped the count) puts it on
  // the zero-refcount set, as that decrement would have; one that lifts it off 0
  // takes it out and makes it a cycle candidate, as the decrement, landing above
  // 0 in eager order, would have.
  void ThreadCache::drain_inc_locked(void) {
    size_t n = inc_log_head;
    if (n == 0) return;
#if ALASKA_ENABLE_EVENT_COUNTERS
    alaska::events::rc_observe_hwm(n);
#endif
    auto &ht = this->runtime.handle_table;
    for (size_t i = 0; i < n; i++) {
      alaska::Mapping *m = inc_log[i];
#if ALASKA_ENABLE_CACHE_PROBE
      alaska::events::probe_mapping_line((uintptr_t)m);
#endif
      if (!ht.is_live_handle(m)) continue;
      int c = m->add_refcount(1);
#if ALASKA_ENABLE_CYCLE_COLLECTION
      if (c == 0) {
        alaska::gc::nullcount_bm_set(m);
        m->set_on_nullcount(true);
      } else if (m->is_on_nullcount()) {
        nullcount_forget(m);
        this->runtime.cycle_collector.register_candidate(m);
      }
#else
      (void)c;
#endif
#if ALASKA_ENABLE_EVENT_COUNTERS
      alaska::events::inc_refcount_event_n(1);
      alaska::events::rc_applied_event(1);
#endif
    }
    inc_log_head = 0;
  }
#endif

  // #define STUB_ALLOCATES_HANDLES


  LTO_INLINE alaska::Mapping *ThreadCache::reverse_lookup(void *heap_ptr) {
    if (this->runtime.heap.contains(heap_ptr)) {
      return ObjectHeader::from(heap_ptr)->get_mapping();
    }
    return nullptr;
  }

  // -------------------------------------------------------------- //
  __attribute__((noinline)) void *ThreadCache::malloc_generic(size_t size, alaska::Mapping &m) {
    if (unlikely(size == 0)) return NULL;

    maybe_collect(size);

    if (unlikely(size >= alaska::max_large_size)) {
      return runtime.huge_allocator.alloc(size);
    }

    int cls = alaska::size_to_class(size);
    if (cls == 0) return NULL;


    SizedPage *page = bins[cls].active;
    if (unlikely(page == nullptr)) page = rotate_sized_page(cls);

    void *ptr = TC_ALIGNED(page->alloc(m, size));
    if (unlikely(ptr == nullptr)) {
      page = rotate_sized_page(cls);
      ptr = TC_ALIGNED(page->alloc(m, size));
    }

    if (unlikely(ptr == nullptr)) {
#ifdef STUB_ALLOCATES_HANDLES
      free_mapping(&m);
#endif
      return nullptr;
    }

    m.set_pointer(ptr);
    return ptr;
  }


  LTO_INLINE void *ThreadCache::malloc(size_t size, bool zero_ignored) {
    if (unlikely(size >= alaska::max_large_size)) {
      return runtime.huge_allocator.alloc(size);
    }
#ifdef STUB_ALLOCATES_HANDLES
    auto *mapping = new_mapping();
#else
    // auto *mapping = (alaska::Mapping *)0x400000008UL;
    auto *mapping = alaska::Mapping::from_handle_id(1);
#endif

    int cls = alaska::size_to_class(size);
    alaska::SizedPage *sp = bins[cls].active;

    if (sp != nullptr) {
      auto &spfl = sp->get_freelist();
      auto *d = TC_ALIGNED(spfl.peek());
      if (d != nullptr) {
        spfl.pop_unchecked(d);


        auto *header = &d->header;
        header->set_mapping(mapping);
        // Store the rounded size (from size class), not the requested size.
        // This ensures ObjectIterator uses correct offsets when walking objects.
        size_t rounded_size = alaska::class_to_size(cls);
        header->set_object_size(rounded_size);
        void *data = header->data();
        mapping->set_pointer(data);

        return data;
      }
    }

    return malloc_generic(size, *mapping);
  }


  void *ThreadCache::halloc_aligned(size_t align, size_t size) {
    if (align <= min_object_align) return this->halloc(size);
    if (unlikely(reserve_wraps(size))) {
      errno = ENOMEM;
      return nullptr;
    }
#if ALASKA_ENABLE_EVENT_COUNTERS
    if (size >= alaska::max_large_size && size < 0x10000) alaska::events::mid_size_event();
#endif
    return runtime.huge_allocator.alloc_aligned(size + alaska::insert_reserve, align);
  }

  void *ThreadCache::malloc_aligned(size_t align, size_t size) {
    if (align <= min_object_align) return this->malloc(size);
    return runtime.huge_allocator.alloc_aligned(size, align);
  }


  LTO_INLINE void *ThreadCache::realloc(void *ptr, size_t new_size) {
    if (unlikely(!runtime.heap.contains(ptr) && !runtime.huge_allocator.owns(ptr))) {
      return __libc_realloc(ptr, new_size);
    }
    auto original_size = this->get_size(ptr);
    void *new_ptr = this->malloc(new_size, true);
    // We should copy the minimum of the two sizes between the allocations.
    size_t copy_size = original_size > new_size ? new_size : original_size;
    handle_memcpy(new_ptr, ptr, copy_size);
    this->free(ptr);
    return new_ptr;
  }



  LTO_INLINE void ThreadCache::free(void *ptr) {
    if (this->runtime.heap.contains(ptr)) {
      auto *heap_page = alaska::Heap::get_page(ptr);


#ifdef STUB_ALLOCATES_HANDLES
      alaska::Mapping *m = ObjectHeader::from(ptr)->get_mapping();
      // Release the mapping

      auto *handle_slab = this->runtime.handle_table.get_slab(m);
      // Use thread-safe atomic free operation
      handle_slab->free(m);
#else
      // auto *m = (alaska::Mapping *)0x400000008UL;
      auto *m = alaska::Mapping::from_handle_id(1);
#endif


      bool heap_owned = FTR_EXPR("ChkOwner", heap_page->is_owned_by(this));

      // Now the slow path.
      if (likely(heap_owned)) {
        FTR_SCOPE("LocalFree");
        heap_page->release_local(*m, ptr);
      } else {
        FTR_SCOPE("RemoteFree");
        heap_page->release_remote(*m, ptr);
      }

    } else if (!runtime.huge_allocator.free(ptr)) {
      __libc_free(ptr);
    }
  }

  // -------------------------------------------------------------- //


  LTO_INLINE size_t ThreadCache::get_size(void *handle) {
    alaska::Mapping *m = alaska::Mapping::from_handle_safe(handle);

    if (m) {
#ifdef ALASKA_SWAP_SUPPORT
      if (m->is_swapped_out()) {
        return m->swapped_object_size();
      }
#endif
      void *ptr = m->get_pointer();
      auto header = alaska::ObjectHeader::from(ptr);
      return header->object_size();
    }


    void *pointer = handle;
    if (runtime.heap.contains(pointer)) {
      // it has an object header.
      return alaska::ObjectHeader::from(pointer)->object_size();
    } else if (runtime.huge_allocator.owns(pointer)) {
      return runtime.huge_allocator.usable_size(pointer);
    } else {
      return foreign_usable_size(pointer);
    }
  }




  void ThreadCache::dump_info(FILE *f) {
    fprintf(f, "ThreadCache %d\n", id);
    fprintf(f, "  heap_churn:       %lu\n", heap_churn.read());
    fprintf(f, "  alloc_rate:       %lu\n", allocation_rate.read());
    fprintf(f, "  free_rate:        %lu\n", free_rate.read());

    for (size_class_t i = 0; i < alaska::num_size_classes; i++) {
      auto &bin = bins[i];
      if (bin.active == nullptr && list_empty(&bin.rest)) continue;

      size_t object_size = alaska::class_to_size(i);
      fprintf(f, "  cls %3zu (sz=%4zu):", i, object_size);

      if (bin.active) {
        fprintf(f, "  active avail=%zu/%ld", bin.active->available() / object_size,
                bin.active->object_capacity());
      } else {
        fprintf(f, "  active=none");
      }

      int rest_count = 0;
      size_t rest_avail = 0;
      SizedPage *entry;
      list_for_each_entry(entry, &bin.rest, tc_list) {
        rest_count++;
        rest_avail += entry->available() / object_size;
      }
      if (rest_count > 0) {
        fprintf(f, "  rest=%d pages avail=%zu", rest_count, rest_avail);
      }
      fprintf(f, "\n");
    }
  }

  __attribute__((noinline)) Mapping *ThreadCache::new_mapping_generic(void) {
    auto m = current_slab->alloc();
    if (m != nullptr) {
      return m;
    }

    // We need to get a new slab from the handle table
    auto new_slab = runtime.handle_table.fresh_slab();
    ALASKA_ASSERT(new_slab != nullptr, "Failed to allocate new handle slab");

    // Update our current slab
    this->current_slab = new_slab;

    // Allocate from the new slab
    return new_slab->alloc();
  }

  void ThreadCache::free_mapping(alaska::Mapping *m) { this->runtime.handle_table.put(m, this); }



  __attribute__((tls_model("initial-exec"))) thread_local alaska::ThreadCache *g_tc = nullptr;

  // Self-resolving dispatch for ThreadCache::current().
  // current_bootstrap runs once (under a mutex), creates the Runtime if needed,
  // then swaps g_current to current_fast so all subsequent calls are a single
  // indirect branch with no init check on the hot path.
  static ThreadCache *current_fast() noexcept;
  static ThreadCache *current_bootstrap() noexcept;

  __attribute__((tls_model("initial-exec"))) thread_local ThreadCache *(*g_current)() noexcept =
      current_bootstrap;

  static ThreadCache *current_fast() noexcept { return g_tc; }

  static pthread_mutex_t init_mutex = PTHREAD_MUTEX_INITIALIZER;

  // pthread key used to call del_threadcache when a thread exits.
  static pthread_key_t tc_cleanup_key;
  static pthread_once_t tc_key_once = PTHREAD_ONCE_INIT;

  static void tc_thread_exit(void *arg) {
    auto *tc = (ThreadCache *)arg;
    if (tc && Runtime::get_ptr() != nullptr) {
      Runtime::get().del_threadcache(tc);
    }
    // A key destructor that runs after this one on the thread (a key made later)
    // and allocates, frees or counts gets a fresh cache, which re-arms the key,
    // not the deleted one. Not before the delete: its drain may want the cache.
    g_tc = nullptr;
    g_current = current_bootstrap;
  }

  static void tc_key_init() { pthread_key_create(&tc_cleanup_key, tc_thread_exit); }

  __attribute__((noinline)) static ThreadCache *current_bootstrap() noexcept {
    pthread_mutex_lock(&init_mutex);
    if (g_current == current_bootstrap) {
      if (Runtime::get_ptr() == nullptr) {
        new Runtime();
      }
    }

    if (g_tc == nullptr) {
      g_tc = Runtime::get().new_threadcache();
      pthread_once(&tc_key_once, tc_key_init);
      pthread_setspecific(tc_cleanup_key, g_tc);
    }

    g_current = current_fast;
    pthread_mutex_unlock(&init_mutex);
    return current_fast();
  }

  // fork(): a thread making its cache holds init_mutex, before tcs_lock.
  void thread_cache_fork_lock(void) { pthread_mutex_lock(&init_mutex); }
  void thread_cache_fork_unlock(void) { pthread_mutex_unlock(&init_mutex); }

  ThreadCache *ThreadCache::current() noexcept {
    if (unlikely(g_tc == nullptr)) {
      return current_bootstrap();
    }

    return g_tc;
  }



  // --- Handle-based Allocation functions --- //

  void *halloc(size_t size) noexcept {
    void *handle = ThreadCache::current()->halloc(size);
#if ALASKA_ENABLE_EVENT_COUNTERS
    if (handle != nullptr) alaska::events::halloc_event();
#endif
    return handle;
  }

  void *hcalloc(size_t nmemb, size_t size) noexcept {
    size_t bytes;
    // nmemb * size must not wrap into a small object, as calloc would not.
    if (__builtin_mul_overflow(nmemb, size, &bytes)) {
      errno = ENOMEM;
      return nullptr;
    }
    void *handle = ThreadCache::current()->halloc(bytes);
    if (handle != nullptr) {
      memset(alaska::Mapping::translate(handle), 0, bytes);
#if ALASKA_ENABLE_EVENT_COUNTERS
      alaska::events::halloc_event();
#endif
    }
    return handle;
  }

  void *hrealloc(void *handle, size_t new_size) noexcept {
    if (handle == nullptr) return halloc(new_size);
    if (new_size == 0) {
      hfree(handle);
      return nullptr;
    }
    return g_current()->hrealloc(handle, new_size);
  }

  void hfree(void *handle) noexcept {
    if (handle == nullptr) return;
#if ALASKA_ENABLE_EVENT_COUNTERS
    alaska::events::hfree_event();
#endif
    g_current()->hfree(handle);
  }

  size_t halloc_usable_size(void *handle) noexcept {
    return ThreadCache::current()->get_size(handle);
  }

  void *halloc_aligned(size_t align, size_t size) noexcept {
    return ThreadCache::current()->halloc_aligned(align, size);
  }


  // --- Stub Allocation functions (pointer-based, not handle-based) --- //

  void *stub_malloc(size_t size) noexcept { return ThreadCache::current()->malloc(size); }

  void *stub_calloc(size_t nmemb, size_t size) noexcept {
    void *handle = ThreadCache::current()->malloc(nmemb * size);
    if (handle != nullptr) {
      memset(alaska::Mapping::translate(handle), 0, nmemb * size);
    }
    return handle;
  }

  void *stub_realloc(void *ptr, size_t new_size) noexcept {
    if (ptr == nullptr) return stub_malloc(new_size);
    if (new_size == 0) {
      stub_free(ptr);
      return nullptr;
    }
    return ThreadCache::current()->realloc(ptr, new_size);
  }

  void stub_free(void *ptr) noexcept {
    if (ptr == nullptr) return;
    ThreadCache::current()->free(ptr);
  }

  size_t stub_malloc_usable_size(void *ptr) noexcept {
    return ThreadCache::current()->get_size(ptr);
  }

  void *stub_malloc_aligned(size_t align, size_t size) noexcept {
    return ThreadCache::current()->malloc_aligned(align, size);
  }


}  // namespace alaska
