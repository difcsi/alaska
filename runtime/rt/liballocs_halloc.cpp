/*
 * This file is part of the Alaska Handle-Based Memory Management System
 *
 * liballocs integration: what halloc, hrealloc and hfree (rt/halloc.cpp) do for libalaska's
 * liballocs allocator (rt/liballocs_allocator.c). Built only with ALASKA_ENABLE_LIBALLOCS.
 */

#include <alaska/Runtime.hpp>
#include <alaska/ThreadCache.hpp>
#include <alaska.h>
#include <alaska/NoStop.h>
#include <alaska/liballocs_allocator.h>

// rt/halloc.cpp
extern alaska::LockedThreadCache get_tc(void);

// The base of the object, where its trailer is found from. For a sized object that is
// the mapping's backing pointer; for a HUGE object there is no mapping -- the value
// halloc returned IS the raw backing pointer. Returns null only for a freed/invalid
// sized handle. (Huge raw pointers are positive, so from_handle_safe returns null for
// them -- that is exactly the huge case.)
static inline void *backing_base(void *result) {
  auto *m = alaska::Mapping::from_handle_safe(result);
  if (m == nullptr) return result;            // huge object: result is the backing base
  return m->is_free() ? nullptr : m->get_pointer();
}

void alaska_liballocs_allocated(void *handle) {
  // The trailer is written through the base after a site cache miss has asked liballocs:
  // hold the object there.
  alaska::Hold hold(handle);
  alaska_liballocs_type_object(backing_base(handle), 0);
}

void alaska_liballocs_reallocated(void *handle, int was_handle) {
  // hrealloc carries the trailer across, if there is one (a malloc-backed huge object has none).
  bool had_trailer = was_handle || alaska::Runtime::get().heap.huge_allocator.has_reserve();
  // The realloc site's type, if it has one; else the type the trailer carried across.
  alaska::Hold hold(handle);
  alaska_liballocs_type_object(backing_base(handle), had_trailer);
}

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

// The program's free. With liballocs loaded an object may have other holders, its lifetime
// policies: then this only lets go of it, and whoever lets go last frees it.
void hfree(void *ptr) {
  if (ptr != NULL && alaska_liballocs_lifetimes()) {
    alaska::Hold hold(ptr);
    int referenced = alaska_leave_to_collector(ptr);
    if (!alaska_liballocs_let_go(backing_base(ptr), referenced)) return;
  }
  alaska_hfree_now(ptr);
}
