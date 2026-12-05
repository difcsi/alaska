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
#include <alaska/core/Runtime.hpp>
#include <alaska/core/ThreadCache.hpp>
#include <alaska/core/EventCounters.hpp>
#include <alaska.h>
#include <errno.h>
#include <stdlib.h>




alaska::LockedThreadCache get_tc(void) { return *alaska::ThreadCache::current(); }



// liballocs integration (weak: builds/runs without liballocs). On each
// halloc/hfree we hand liballocs the object's *backing base* so it can bind the
// pending allocation site (stashed by allocscc in liballocs' __current_allocsite)
// to that object, and seed the object's trailing insert. See liballocs'
// src/allocators/alaska.c. Without liballocs each costs one test of a weak address.
extern "C" void __liballocs_notify_alaska_alloc(void *backing_base, unsigned long requested_size)
    __attribute__((weak));
extern "C" void __liballocs_notify_alaska_free(void *backing_base) __attribute__((weak));
// A handle kept its identity across hrealloc but has a new backing and size:
// liballocs' record of the object (keyed by backing base) has to follow it.
extern "C" void __liballocs_notify_alaska_realloc(void *old_base, void *new_base,
    unsigned long requested_size) __attribute__((weak));

// Base-level notifications: bind/drop liballocs metadata for an already-resolved
// backing base (used by the realloc path, which must capture the OLD base before
// the object moves).
static inline void notify_alloc_base(void *base, size_t requested_size) {
  if (__liballocs_notify_alaska_alloc != nullptr && base != nullptr)
    __liballocs_notify_alaska_alloc(base, requested_size);
}

static inline void notify_free_base(void *base) {
  if (__liballocs_notify_alaska_free != nullptr && base != nullptr)
    __liballocs_notify_alaska_free(base);
}

static inline void notify_alloc(void *result, size_t requested_size) {
  if (__liballocs_notify_alaska_alloc == nullptr) return;  // liballocs not loaded
  notify_alloc_base(alaska_liballocs_backing_base(result), requested_size);
}

static inline void notify_free(void *ptr) {
  if (__liballocs_notify_alaska_free == nullptr) return;  // liballocs not loaded
  notify_free_base(alaska_liballocs_backing_base(ptr));
}



#if ALASKA_ENABLE_REFCOUNT
// Zero new handle objects, to the end of the slot. The refcount dec write-barrier
// reads a slot's old value before overwriting it and hands it to alaska_dec_refcount,
// and dec-on-free scans the whole slot: an as-yet-unwritten word must read as null,
// not as a stale handle. A raw object is left alone: the huge allocator hands out
// fresh or MADV_DONTNEED'd pages, already zero, and touching them costs their RSS.
static void *zeroed(void *handle) {
  auto *m = alaska::Mapping::from_handle_safe(handle);
  if (m != nullptr) memset(m->get_pointer(), 0, alaska::halloc_usable_size(handle));
  return handle;
}
#endif

void *alaska_halloc(size_t sz) noexcept {
#ifdef MALLOC_BYPASS
  return ::malloc(sz);
#endif
#if ALASKA_ENABLE_REFCOUNT
  void *result = zeroed(alaska::halloc(sz));
#else
  void *result = alaska::halloc(sz);
#endif
  // After the zeroing: liballocs writes the object's insert.
  if (result != NULL) notify_alloc(result, sz);
  return result;
}

void *alaska_hcalloc(size_t nmemb, size_t size) {
#ifdef MALLOC_BYPASS
  return ::calloc(nmemb, size);
#endif
  size_t sz;
  // nmemb * size must not wrap into a small object, as calloc would not.
  if (__builtin_mul_overflow(nmemb, size, &sz)) {
    errno = ENOMEM;
    return NULL;
  }
#if ALASKA_ENABLE_REFCOUNT
  void *result = zeroed(alaska::halloc(sz));
#else
  void *result = alaska::hcalloc(nmemb, size);
#endif
  if (result != NULL) notify_alloc(result, sz);
  return result;
}

// Reallocate a handle
void *alaska_hrealloc(void *handle, size_t new_size) {
#ifdef MALLOC_BYPASS
  return ::realloc(handle, new_size);
#endif
  // realloc(NULL, size) is alaska_halloc(size), zeroed as any new object.
  if (handle == NULL) return alaska_halloc(new_size);
  // realloc(handle, 0) is free(handle), with the children dropped as on free.
  if (new_size == 0) {
    alaska_hfree_now(handle);
    return NULL;
  }
  if (__liballocs_notify_alaska_alloc == nullptr && __liballocs_notify_alaska_free == nullptr &&
      __liballocs_notify_alaska_realloc == nullptr)
    return alaska::hrealloc(handle, new_size);

  // A foreign pointer goes to glibc's realloc; liballocs has no record of it.
  bool old_was_handle = alaska::Mapping::from_handle_safe(handle) != nullptr;
  if (!old_was_handle && !alaska::Runtime::get().huge_allocator.owns(handle))
    return alaska::hrealloc(handle, new_size);

  // Capture the old backing base BEFORE the realloc moves/frees the object, so we
  // can drop its liballocs metadata afterward.
  void *old_base = alaska_liballocs_backing_base(handle);

  // A handle grown into a raw object loses its handle: the realloc frees it and
  // returns the raw object's own address. liballocs keys its record of an object
  // by handle, and finds the handle through the backing base, which stops leading
  // to it once the slot is free. So the record is dropped here, before the realloc,
  // and not after it with the other cases. (main-rc 88f09484)
  bool leaves_handle =
      old_was_handle && alaska::should_be_huge_object(new_size + alaska::insert_reserve);
  if (leaves_handle) notify_free_base(old_base);

  void *result = alaska::hrealloc(handle, new_size);
  if (result == NULL) return NULL;

  // Any realloc with a raw object on either side returns a new value: the new
  // object's insert is not initialised and liballocs has no record of it. Seed it
  // as alaska_halloc would, and forget the old object's record. The handle->handle
  // case keeps its insert (ThreadCache::hrealloc moves it to the new end), so its
  // lifetime-policy mask (e.g. a manual pin) survives; liballocs' record, keyed
  // by the handle, is still the object's, but the object has a new base and size.
  bool new_is_handle = alaska::Mapping::from_handle_safe(result) != nullptr;
  if (!(old_was_handle && new_is_handle)) {
    void *new_base = alaska_liballocs_backing_base(result);
    if (!leaves_handle && old_base != new_base) notify_free_base(old_base);
    notify_alloc_base(new_base, new_size);
  } else if (__liballocs_notify_alaska_realloc != nullptr) {
    __liballocs_notify_alaska_realloc(old_base, alaska_liballocs_backing_base(result), new_size);
  }
  return result;
}



// The genuine backing free, which alaska_hfree wraps.
void alaska_hfree_now(void *ptr) {
#ifdef MALLOC_BYPASS
  return ::free(ptr);
#endif
  if (unlikely(ptr == NULL)) return;

  // Drop liballocs' record now, while a handle still resolves to its backing;
  // the deferred free below does not notify again.
  notify_free(ptr);

#if ALASKA_ENABLE_REFCOUNT
  // Deferred dec-on-free is the default: queue the handle, with the live children
  // it holds, instead of scanning and freeing it on this hot path (see
  // ThreadCache::defer_free). Opt out with ALASKA_NO_FREE_DEC_DEFER=1 (run the scan
  // inline instead) or disable dec-on-free entirely with ALASKA_NO_FREE_DEC=1.
  static int defer = -1;
  if (defer < 0) {
    bool free_dec_on = (getenv("ALASKA_NO_FREE_DEC") == nullptr);
    bool defer_off = (getenv("ALASKA_NO_FREE_DEC_DEFER") != nullptr);
    defer = (free_dec_on && !defer_off) ? 1 : 0;
  }
  if (defer) {
#if ALASKA_ENABLE_EVENT_COUNTERS
    alaska::events::hfree_event();
#endif
    alaska::ThreadCache::current()->defer_free(ptr);
    return;
  }

  // Inline path: drop the references this object held while it is still readable.
  // A no-op if ALASKA_NO_FREE_DEC=1.
#if ALASKA_ENABLE_DEFER_RC
  // Our own logged increments first: a child counted only in the log would
  // otherwise drop below its true count here.
  alaska::ThreadCache::current()->drain_inc();
#endif
  alaska_hfree_dec_children(ptr);
#endif

  alaska::hfree(ptr);
}

void alaska_hfree(void *ptr) { alaska_hfree_now(ptr); }




size_t alaska_usable_size(void *ptr) {
#ifdef MALLOC_BYPASS
  return ::malloc_usable_size(ptr);
#endif
  return alaska::halloc_usable_size(ptr);
}








// ----------- Translate hit/miss ------------ //


#define ENABLE_HITMISS_TRACKING

#ifdef ENABLE_HITMISS_TRACKING
struct HitMiss {
  const char *key;
  uint64_t hit;
  uint64_t miss;
  uint64_t originalNull;
};

static int compare_hitmiss(const void *a, const void *b) {
  const HitMiss *hm_a = (const HitMiss *)a;
  const HitMiss *hm_b = (const HitMiss *)b;

  // Sort by hits in descending order (more hits at top)
  if (hm_b->hit > hm_a->hit) return 1;
  if (hm_b->hit < hm_a->hit) return -1;

  // Secondary sort by misses in ascending order (fewer misses at top)
  if (hm_a->miss > hm_b->miss) return 1;
  if (hm_a->miss < hm_b->miss) return -1;

  return 0;
}

static ck::map<const char *, HitMiss> hitmiss;

extern "C" void __alaska_track_hitmiss(const char *key, uint64_t original, uint64_t result) {
  auto &hm = hitmiss[key];
  if (original == 0) hm.originalNull++;
  hm.key = key;

  if (original != result) {
    hm.hit++;
  } else {
    hm.miss++;
  }
}



__attribute__((destructor)) void __alaska_hitmiss_exit(void) {
  return;
  auto &rt = alaska::Runtime::get();
  auto faults = rt.handle_faults.read();
  auto fps = rt.handle_faults.digest();
  fprintf(stderr, "Handle faults: %lu (%.2f per second)\n", faults, fps);

  ck::vec<HitMiss> vhm;
  // dump hitmiss
  for (auto &[k, hm] : hitmiss) {
    vhm.push(hm);
  }

  // Sort by total hit+miss in descending order
  qsort(vhm.data(), vhm.size(), sizeof(HitMiss), compare_hitmiss);

  long handles = 0;
  long ptrs = 0;
  long mixes = 0;
  long total_branches = 0;
  long removed_branches = 0;

  FILE *profile_stream = fopen("alaska.hprof", "w");

  for (auto &hm : vhm) {
    printf("[ ");
    auto total = hm.hit + hm.miss;
    total_branches += total;

    char profile_result = '?';

    if (hm.hit == 0 && hm.miss != 0) {
      // all miss! (BLUE) (All pointers, no handles)
      printf("\e[34mPTR\e[0m");
      removed_branches += total;
      profile_result = 'P';
      ptrs++;
    } else if (hm.hit != 0 && hm.miss == 0) {
      // all hit! (GREEN) (All handles, no pointers)
      printf("\e[32mHDL\e[0m");
      handles++;
      profile_result = 'H';
      removed_branches += total;
    } else {
      // unknown! (RED)
      printf("\e[31mMIX\e[0m");
      profile_result = '?';
      mixes++;
    }
    printf(" ]");


    fprintf(profile_stream, "%c %s\n", profile_result, hm.key);

    printf("%12zu %12zu (%7.2f%%) %s\n", hm.hit, hm.miss, 100.0 * (hm.hit) / (float)total, hm.key);
  }

  printf("handles: %ld, ptrs: %ld, mixes: %ld\n", handles, ptrs, mixes);
  printf("total branches:   %16lu\n", total_branches);
  printf("removed branches: %16lu   (%7.2f%%)\n", removed_branches,
         100.0f * removed_branches / (float)total_branches);

  fclose(profile_stream);
}

#endif  // ENABLE_HITMISS_TRACKING
