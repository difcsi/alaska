#include <alaska/util/PersistentAllocation.h>
#include <alaska/util/Arena.hpp>

#include <alaska/util/LazyGlobal.hpp>
#include <alaska/util/NoStop.hpp>

namespace alaska {
  static LazyGlobal<Arena> persistent_allocation_arena;
  // Thread caches (under init_mutex) and heap pages (under the heap's lock) are
  // made concurrently: the arena is not thread-safe. As internal_alloc: never
  // stop a thread holding the lock.
  static int persistent_allocation_lock;

  void *PersistentAllocation::operator new(size_t size) {
    alaska::NoStopRegion ns;
    while (__atomic_test_and_set(&persistent_allocation_lock, __ATOMIC_ACQUIRE)) {
    }
    void *p = persistent_allocation_arena->push(size);
    __atomic_clear(&persistent_allocation_lock, __ATOMIC_RELEASE);
    return p;
  }

  void persistent_allocation_fork_lock(void) {
    while (__atomic_test_and_set(&persistent_allocation_lock, __ATOMIC_ACQUIRE)) {
    }
  }
  void persistent_allocation_fork_unlock(void) {
    __atomic_clear(&persistent_allocation_lock, __ATOMIC_RELEASE);
  }

  void PersistentAllocation::operator delete(void *ptr) {
    // alaska::printf("Invalid call to delete made for persistent allocation object at %p\n", ptr);
  }


}  // namespace alaska