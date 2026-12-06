#pragma once

#include <stdint.h>
#include <stdlib.h>

namespace alaska {


  // Inherit from this class to use the persistent allocation arena.
  // Objects which are allocated using this class *cannot* be freed.
  // fork(): the arena's lock, held across it.
  void persistent_allocation_fork_lock(void);
  void persistent_allocation_fork_unlock(void);

  class PersistentAllocation {
    public:
    void *operator new(size_t size);
    void operator delete(void *ptr);
  };

}