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
 * The symbols are exported with default visibility so liballocs (loaded as a
 * separate DSO / preload) can weak-import them at load time, mirroring how
 * stackscan's handle_query.c weak-imports alaska_translate.
 */

#include <alaska/Runtime.hpp>
#include <alaska/Heap.hpp>
#include <alaska/HeapPage.hpp>
#include <stddef.h>

#define ALASKA_EXPORT __attribute__((visibility("default")))

// Start of Alaska's contiguous backing heap, or NULL before the runtime exists.
extern "C" ALASKA_EXPORT void *alaska_heap_start(void) {
  // The Runtime singleton pointer (g_runtime) is published before the heap/page
  // table are constructed, so get_ptr() can return non-null while rt->heap is still
  // garbage -- dereferencing it then crashes. This matters because liballocs (the
  // preload) starts routing metadata queries here the moment its lazy dlsym resolves
  // our symbols, and the first such queries arrive while libalaska itself is still
  // being mmap'd/loaded. is_initialized() reads a plain volatile bool, so it is safe
  // to call at any point; gate every heap-touching accessor on it.
  if (!alaska::is_initialized()) return nullptr;
  auto *rt = alaska::Runtime::get_ptr();
  if (rt == nullptr) return nullptr;
  return rt->heap.pm.get_start();
}

// Size in bytes of Alaska's contiguous backing heap.
extern "C" ALASKA_EXPORT unsigned long alaska_heap_size(void) {
  return (unsigned long)alaska::heap_size;
}

// Given a raw BACKING pointer (interior pointers allowed), return the start of
// the object that contains it, or NULL if the pointer is in neither Alaska's
// sized heap nor a huge object's mmap, or is where a page has no object: a free
// slot (whose trailer is not an object's), its headers or its tail.
extern "C" ALASKA_EXPORT void *alaska_object_base(void *backing) {
  if (!alaska::is_initialized()) return nullptr;
  auto *rt = alaska::Runtime::get_ptr();
  if (rt == nullptr) return nullptr;
  alaska::HeapPage *page = rt->heap.pt.get_unaligned(backing);
  if (page != nullptr) return page->object_base(backing);
  // Not in the sized heap: maybe a huge object (separate mmap, not in the page table).
  return rt->heap.huge_allocator.object_base(backing);
}

// Inverse of alaska_translate: the handle (with offset) by which the object
// containing BACKING is reached, or NULL if it has none (no object there, a huge
// object). For a sized object this is a page-table lookup and a read of the slot's
// header.
extern "C" ALASKA_EXPORT void *alaska_handle_for(void *backing) {
  if (!alaska::is_initialized()) return nullptr;
  auto *rt = alaska::Runtime::get_ptr();
  if (rt == nullptr) return nullptr;
  alaska::HeapPage *page = rt->heap.pt.get_unaligned(backing);
  if (page == nullptr) return nullptr;  // not in the sized heap (maybe huge)
  void *base = page->object_base(backing);
  if (base == nullptr) return nullptr;
  alaska::Mapping *m = page->mapping_of(base);
  if (m == nullptr) return nullptr;
  uint32_t offset = (uint32_t)((uintptr_t)backing - (uintptr_t)base);
  return m->to_handle(offset);
}

// Size liballocs should use for the object containing a raw BACKING pointer, or
// 0 if it owns neither a sized- nor huge-heap object there. This is the heap
// slot size (caller request PLUS the trailing-insert reserve, rounded up) -- NOT
// the exact requested size, which is alaska_object_requested_size; insert_for_chunk
// needs the slot size so the insert lands on the reserved tail. NOTE: this works on
// the backing pointer directly -- unlike alaska_usable_size(), which expects a *handle*.
extern "C" ALASKA_EXPORT unsigned long alaska_object_size(void *backing) {
  if (!alaska::is_initialized()) return 0;
  auto *rt = alaska::Runtime::get_ptr();
  if (rt == nullptr) return 0;
  alaska::HeapPage *page = rt->heap.pt.get_unaligned(backing);
  if (page != nullptr) {
    void *base = page->object_base(backing);
    return base ? (unsigned long)page->size_of(base) : 0;
  }
  // Not in the sized heap: maybe a huge object. backing_size_of() already folds
  // in the insert reserve, mirroring the sized page's slot size.
  return (unsigned long)rt->heap.huge_allocator.backing_size_of(backing);
}

// alaska_object_size of an object's BASE its caller holds (the free's): no lock, so a
// huge object, not in the page table, must be one (its header gives its size).
extern "C" unsigned long alaska_object_size_of_base(void *base) {
  if (!alaska::is_initialized()) return 0;
  auto *rt = alaska::Runtime::get_ptr();
  if (rt == nullptr) return 0;
  alaska::HeapPage *page = rt->heap.pt.get_unaligned(base);
  if (page != nullptr) return (unsigned long)page->size_of(base);
  return (unsigned long)rt->heap.huge_allocator.backing_size_of_base(base);
}

// The size the caller asked for, for the object containing a raw BACKING pointer:
// alaska_object_size less the insert reserve and the alignment padding (both kept in
// the page's metadata, so it survives moves), or the huge object's exact size; 0 if
// alaska owns no object there.
extern "C" ALASKA_EXPORT unsigned long alaska_object_requested_size(void *backing) {
  if (!alaska::is_initialized()) return 0;
  auto *rt = alaska::Runtime::get_ptr();
  if (rt == nullptr) return 0;
  alaska::HeapPage *page = rt->heap.pt.get_unaligned(backing);
  if (page != nullptr) {
    void *base = page->object_base(backing);
    return base ? (unsigned long)page->requested_size_of(base) : 0;
  }
  return (unsigned long)rt->heap.huge_allocator.requested_size_of(backing);
}

// Whether this thread is running alaska's barrier, with the world stopped.
// libalaska's liballocs allocator must not call liballocs then: a stopped thread
// may hold liballocs' lock. (A thread the barrier does not stop may.)
extern "C" int alaska_stopped_the_world(void) {
  auto *rt = alaska::Runtime::get_ptr();
  return rt != nullptr && __atomic_load_n(&rt->in_barrier, __ATOMIC_RELAXED) &&
         pthread_equal(rt->barrier_owner, pthread_self());
}
