/*
 * This file is part of the Alaska Handle-Based Memory Management System
 *
 * liballocs integration: raw-pointer metadata helpers.
 *
 * These functions let liballocs answer metadata queries (base/size) for objects
 * living in Alaska's backing heap. They operate purely on *raw backing pointers*
 * -- the kind liballocs already holds after stackscan's translate-then-index --
 * and never inspect the handle bit. Handles are an Alaska concept; liballocs
 * stays handle-agnostic and only learns about a heap region of raw addresses.
 *
 * An object here is what alaska_halloc made: a handle's backing (the bytes after
 * its ObjectHeader, in a sized page of the heap) or a raw object from the huge
 * allocator, outside the heap. Either one ends with the trailing-insert reserve
 * (alaska::insert_reserve), and alaska_object_size includes it: liballocs puts
 * its insert at base + size - sizeof(struct insert). Bases are 8-aligned, sizes
 * a multiple of 16 for a handle and of the page for a raw object (less the header).
 *
 * The symbols are exported with default visibility so liballocs (loaded as a
 * separate DSO / preload) can weak-import them at load time, mirroring how
 * stackscan's handle_query.c weak-imports alaska_translate.
 */

#include <alaska/core/Runtime.hpp>
#include <alaska/core/ThreadCache.hpp>
#include <alaska/heaps/Heap.hpp>
#include <alaska/heaps/HeapPage.hpp>
#include <alaska/heaps/HugeAllocator.hpp>
#include <stddef.h>

#define LIBALLOCS_EXPORT extern "C" __attribute__((visibility("default")))

// The runtime, or null while it does not exist yet. liballocs (the preload)
// starts routing metadata queries here the moment it resolves our symbols, which
// can be while libalaska itself is still being loaded; is_initialized() reads a
// plain volatile bool, so it is safe at any point. Every heap-touching accessor
// is gated on it.
static alaska::Runtime *runtime(void) {
  if (!alaska::is_initialized()) return nullptr;
  return alaska::Runtime::get_ptr();
}

// The heap page holding `backing`, or null: outside the heap, or a heap page
// no thread has used yet.
static alaska::HeapPage *page_of(alaska::Runtime *rt, void *backing) {
  if (!rt->heap.contains(backing)) return nullptr;
  return alaska::Heap::get_page(backing);
}

// Start of Alaska's contiguous backing heap, or NULL before the runtime exists.
LIBALLOCS_EXPORT void *alaska_heap_start(void) {
  auto *rt = runtime();
  if (rt == nullptr) return nullptr;
  return rt->heap.base_pointer();
}

// Size in bytes of Alaska's contiguous backing heap.
LIBALLOCS_EXPORT unsigned long alaska_heap_size(void) {
  auto *rt = runtime();
  if (rt == nullptr) return 0;
  return (unsigned long)rt->heap.size();
}

// Given a raw BACKING pointer (interior pointers allowed), return the start of
// the object that contains it, or NULL if neither a heap page nor the huge
// allocator has a live object there. A pointer one past an object's end is in
// the next object's header (or the next raw object's), never in this object.
LIBALLOCS_EXPORT void *alaska_object_base(void *backing) {
  auto *rt = runtime();
  if (rt == nullptr) return nullptr;
  if (rt->heap.contains(backing)) {
    auto *page = page_of(rt, backing);
    return page ? page->object_base(backing) : nullptr;
  }
  return rt->huge_allocator.object_base(backing);
}

// Inverse of alaska_translate: the handle (with offset) by which the object
// containing BACKING is reached, or NULL if it has none (a free slot, a raw
// object). liballocs asks it for an object's base, and keys its record of the
// object by the answer: unlike the base, the handle stays the same when
// compaction or hrealloc moves the object.
LIBALLOCS_EXPORT void *alaska_handle_for(void *backing) {
  auto *rt = runtime();
  if (rt == nullptr) return nullptr;
  auto *page = page_of(rt, backing);
  if (page == nullptr) return nullptr;
  alaska::Mapping *m = page->mapping_of(backing);
  if (m == nullptr) return nullptr;
  uint32_t offset = (uint32_t)((uintptr_t)backing - (uintptr_t)page->object_base(backing));
  return m->to_handle(offset);
}

// Size liballocs should use for the object containing a raw BACKING pointer, or
// 0 if there is none. This is the object's whole size -- the request rounded up
// to its size class (or page), PLUS the trailing-insert reserve -- NOT the exact
// requested size; liballocs' get_info overrides it with the exact size from its
// side table, but insert_for_chunk needs this size so the insert lands on the
// reserved tail. NOTE: this works on the backing pointer directly -- unlike
// alaska_usable_size(), which expects a *handle*.
LIBALLOCS_EXPORT unsigned long alaska_object_size(void *backing) {
  auto *rt = runtime();
  if (rt == nullptr) return 0;
  if (rt->heap.contains(backing)) {
    auto *page = page_of(rt, backing);
    return page ? (unsigned long)page->size_of(backing) : 0;
  }
  void *base = rt->huge_allocator.object_base(backing);
  return base ? (unsigned long)rt->huge_allocator.usable_size(base) : 0;
}

// For a raw BACKING pointer that lands in an *allocated* Alaska heap page,
// report the extent [base, base+size) of the containing page and return 1;
// return 0 otherwise. liballocs uses this to lazily claim that page as a
// bigalloc the first time a query for it misses, so queries route to the
// Alaska allocator. Page-granular (not whole-heap) so each bigalloc stays well
// under liballocs' max-bigalloc size and nesting stays simple.
LIBALLOCS_EXPORT int alaska_heap_page_extent(
    void *backing, void **out_base, unsigned long *out_size) {
  auto *rt = runtime();
  if (rt == nullptr) return 0;
  if (rt->heap.contains(backing)) {
    auto *page = page_of(rt, backing);
    if (page == nullptr) return 0;
    if (out_base) *out_base = page->start();
    if (out_size) *out_size = (unsigned long)alaska::page_size;
    return 1;
  }
  // Outside the heap: a raw object lives in its own page run or mapping. Report
  // that whole region so liballocs claims it as one bigalloc; the per-object
  // base/size then comes from alaska_object_base/size above.
  void *base = nullptr;
  size_t size = 0;
  if (!rt->huge_allocator.extent_of(backing, &base, &size)) return 0;
  if (out_base) *out_base = base;
  if (out_size) *out_size = (unsigned long)size;
  return 1;
}

// The backing base liballocs binds metadata to, for what alaska_halloc returned.
// For a handle that is the mapping's backing pointer; a raw object has no
// mapping -- the value halloc returned IS the backing base. Null only for a
// freed handle.
LIBALLOCS_EXPORT void *alaska_liballocs_backing_base(void *result) {
  auto *m = alaska::Mapping::from_handle_safe(result);
  if (m == nullptr) return result;
  return m->is_free() ? nullptr : m->get_pointer();
}

// The bytes at the end of every object that are liballocs' insert, as the build
// set ALASKA_LIBALLOCS_INSERT_RESERVE. With 0 there is no room: liballocs must
// not write an insert, or it lands on the caller's bytes.
LIBALLOCS_EXPORT unsigned long alaska_liballocs_insert_reserve(void) {
  return (unsigned long)alaska::insert_reserve;
}
