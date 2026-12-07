#include <alaska/util/PersistentAllocation.h>
#include <alaska/util/Arena.hpp>

#include <alaska/util/LazyGlobal.hpp>
#include <alaska/util/NoStop.hpp>
#include <ck/lock.h>

namespace alaska {
  static LazyGlobal<Arena> persistent_allocation_arena;
  // Thread caches (under init_mutex) and heap pages (under the heap's lock) are
  // made concurrently: the arena is not thread-safe. As internal_alloc: never
  // stop a thread holding the lock.
  static ck::mutex persistent_allocation_lock;

  void *PersistentAllocation::operator new(size_t size) {
    alaska::NoStopRegion ns;
    ns.acquire(persistent_allocation_lock);
    void *p = persistent_allocation_arena->push(size);
    persistent_allocation_lock.unlock();
    return p;
  }

  void persistent_allocation_fork_lock(void) { persistent_allocation_lock.lock(); }
  void persistent_allocation_fork_unlock(void) { persistent_allocation_lock.unlock(); }

  void PersistentAllocation::operator delete(void *ptr) {
    // alaska::printf("Invalid call to delete made for persistent allocation object at %p\n", ptr);
  }


}  // namespace alaska