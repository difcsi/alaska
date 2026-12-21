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


#include <malloc.h>
#include <stdlib.h>
#include <stdint.h>

#include <alaska/Heap.hpp>
#include <alaska/HugeObjectAllocator.hpp>
#include <alaska/liballoc.h>
#include <alaska/NoStop.h>
#include <alaska/list_head.h>
#if ALASKA_ENABLE_LIBALLOCS
#include <alaska/liballocs_allocator.h>
#endif

// Bytes reserved at the END of every huge object for a liballocs trailing
// `struct insert` (the object's type and lifetime-policy mask). Same knob as the
// sized heap (see core/ThreadCache.cpp); 0 in vanilla Alaska, which makes every
// change below a no-op. Folded into the mmap size so the insert lives past the
// user's bytes, and reported by backing_size_of() so liballocs' insert_for_chunk
// lands on it. See rt/liballocs_allocator.c.
#ifndef ALASKA_LIBALLOCS_INSERT_RESERVE
#define ALASKA_LIBALLOCS_INSERT_RESERVE 0
#endif

namespace alaska {
  HugeObjectAllocator::HugeObjectAllocator(HugeAllocationStrategy strat)
      : strat(strat) {
    INIT_LIST_HEAD(&this->allocations);
  }

  HugeObjectAllocator::~HugeObjectAllocator() {
    HugeHeader *entry, *temp;
    // Iterate over the list safely
    list_for_each_entry_safe(entry, temp, &this->allocations, list) {
      // Remove the entry from the list
      list_del(&entry->list);
#if ALASKA_ENABLE_LIBALLOCS
      // As in free().
      if (&alaska_liballocs_unregister_huge) alaska_liballocs_unregister_huge(entry);
#endif
      alaska::mmap_free((void*)entry, entry->mapping_size);
    }
  }



  bool HugeObjectAllocator::fits(size_t size) {
    return size <= SIZE_MAX - (ALASKA_LIBALLOCS_INSERT_RESERVE + sizeof(HugeHeader) + 4095 + 7);
  }

  void* HugeObjectAllocator::allocate(size_t size) {
    if (!fits(size)) return nullptr;
    if (strat == HugeAllocationStrategy::MALLOC_BACKED) {
      return ::malloc(size);
    }
    ALASKA_ASSERT(strat == HugeAllocationStrategy::CUSTOM_MMAP_BACKED, "Invalid huge strat");

    // Reserve room past the user's bytes for liballocs' trailing insert (0 unless
    // the build injected a reserve). allocation_size stays the caller's exact
    // request -- only the mapping grows -- so size_of()/realloc semantics are
    // unchanged; backing_size_of() adds the reserve back, at reserve_offset(), for the
    // insert math.
    size_t mapping_size =
        ((reserve_offset(size) + ALASKA_LIBALLOCS_INSERT_RESERVE + sizeof(HugeHeader)) + 4095) & ~4095;
    if (mapping_size < 4096) {
      mapping_size = 4096;
    }

    HugeHeader* header;
    {
      alaska::NoStopRegion ns;
      ck::scoped_lock l(m_lock);

      // Allocate memory using mmap
      void* memory = alaska::mmap_alloc(mapping_size);
      if (memory == nullptr) return nullptr;

      // Create a HugeHeader object to store metadata
      header = reinterpret_cast<HugeHeader*>(memory);
      header->mapping_size = mapping_size;
      header->allocation_size = size;

      // Add the allocated memory to the list
      list_add(&header->list, &this->allocations);
      if ((uintptr_t)memory < m_lo) __atomic_store_n(&m_lo, (uintptr_t)memory, __ATOMIC_RELEASE);
      if ((uintptr_t)memory + mapping_size > m_hi)
        __atomic_store_n(&m_hi, (uintptr_t)memory + mapping_size, __ATOMIC_RELEASE);
    }
#if ALASKA_ENABLE_LIBALLOCS
    // Outside the no-stop region: liballocs' lock may be held by a thread the
    // barrier stops.
    if (&alaska_liballocs_register_huge) alaska_liballocs_register_huge(header, mapping_size);
#endif

    // Return a pointer to the user memory
    return header->data();
  }


  bool HugeObjectAllocator::free(void* ptr) {
    if (strat == HugeAllocationStrategy::MALLOC_BACKED) {
      ::free(ptr);
      return true;
    }
    ALASKA_ASSERT(strat == HugeAllocationStrategy::CUSTOM_MMAP_BACKED, "Invalid huge strat");
    HugeHeader* header;
    {
      alaska::NoStopRegion ns;
      ck::scoped_lock l(m_lock);

      // Get the HugeHeader object from the user pointer
      header = find_header(ptr);
      if (header == nullptr) return false;

      // Remove the entry from the list
      list_del(&header->list);
    }
#if ALASKA_ENABLE_LIBALLOCS
    // Our bigalloc goes first: at the munmap liballocs drops the mapping's. Outside the
    // no-stop region, as in allocate().
    if (&alaska_liballocs_unregister_huge) alaska_liballocs_unregister_huge(header);
#endif

    // Free the memory using mmap
    alaska::mmap_free((void*)header, header->mapping_size);
    return true;
  }


  size_t HugeObjectAllocator::size_of(void* ptr) {
    if (strat == HugeAllocationStrategy::MALLOC_BACKED) return ::malloc_usable_size(ptr);

    alaska::NoStopRegion ns;
    ck::scoped_lock l(m_lock);
    HugeHeader* header = find_header(ptr);
    if (header != nullptr) {
      return header->allocation_size;
    }
    return 0;
  }


  bool HugeObjectAllocator::owns(void* ptr) {
    if (strat == HugeAllocationStrategy::MALLOC_BACKED) return true;

    alaska::NoStopRegion ns;
    ck::scoped_lock l(m_lock);
    // If the header is null, this allocator doesn't own it.
    return find_header(ptr) != nullptr;
  }

  HugeObjectAllocator::HugeHeader* HugeObjectAllocator::find_header(void* ptr) {
    HugeHeader* entry;
    // Iterate over the list
    list_for_each_entry(entry, &this->allocations, list) {
      // Check if the user pointer matches the data pointer in the header
      if (entry->data() == ptr) {
        return entry;
      }
    }
    // If no matching header is found, return nullptr
    return nullptr;
  }

  HugeObjectAllocator::HugeHeader* HugeObjectAllocator::find_header_containing(void* ptr) {
    HugeHeader* entry;
    list_for_each_entry(entry, &this->allocations, list) {
      auto base = (uintptr_t)entry->data();
      // Match against the user range only (not the reserved insert tail), so an
      // interior pointer into the reserve is not reported as user data -- mirrors
      // the sized heap, whose object_base also covers only the requested bytes.
      if ((uintptr_t)ptr >= base && (uintptr_t)ptr < base + entry->allocation_size) {
        return entry;
      }
    }
    return nullptr;
  }

  void* HugeObjectAllocator::object_base(void* interior) {
    if (strat != HugeAllocationStrategy::CUSTOM_MMAP_BACKED) return nullptr;
    if ((uintptr_t)interior < __atomic_load_n(&m_lo, __ATOMIC_ACQUIRE) ||
        (uintptr_t)interior >= __atomic_load_n(&m_hi, __ATOMIC_ACQUIRE))
      return nullptr;
    alaska::NoStopRegion ns;
    ck::scoped_lock l(m_lock);
    HugeHeader* header = find_header_containing(interior);
    return header ? header->data() : nullptr;
  }

  size_t HugeObjectAllocator::backing_size_of(void* interior) {
    if (strat != HugeAllocationStrategy::CUSTOM_MMAP_BACKED) return 0;
    alaska::NoStopRegion ns;
    ck::scoped_lock l(m_lock);
    HugeHeader* header = find_header_containing(interior);
    if (header == nullptr) return 0;
    return reserve_offset(header->allocation_size) + ALASKA_LIBALLOCS_INSERT_RESERVE;
  }

  size_t HugeObjectAllocator::backing_size_of_base(void* base) {
    if (strat != HugeAllocationStrategy::CUSTOM_MMAP_BACKED) return 0;
    return reserve_offset(HugeHeader::from_data(base)->allocation_size) + ALASKA_LIBALLOCS_INSERT_RESERVE;
  }

  size_t HugeObjectAllocator::requested_size_of(void* interior) {
    if (strat != HugeAllocationStrategy::CUSTOM_MMAP_BACKED) return 0;
    alaska::NoStopRegion ns;
    ck::scoped_lock l(m_lock);
    HugeHeader* header = find_header_containing(interior);
    return header ? header->allocation_size : 0;
  }

}  // namespace alaska
