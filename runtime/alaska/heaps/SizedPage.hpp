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

#pragma once

#include <alaska/handles/ObjectHeader.hpp>
#include <alaska/heaps/HeapPage.hpp>
#include <alaska/heaps/SizeClass.hpp>
#include <alaska/util/ShardedFreeList.hpp>
#include <alaska/util/SizedAllocator.hpp>

namespace alaska {
  struct Block;

  // A SizedPage allocates objects of one specific size class.
  class SizedPage final : public alaska::HeapPage {
   public:
    using HeapPage::HeapPage;
    ~SizedPage(void) override;


    void *alloc(const alaska::Mapping &m, alaska::AlignedSize size) override alaska_attr_malloc;
    bool release_local(const alaska::Mapping &m, void *ptr) override;
    bool release_remote(const alaska::Mapping &m, void *ptr) override;
    size_t committed_bytes(void) override { return committed(); }
    void *object_base(void *ptr) override;
    size_t size_of(void *ptr) override;
    alaska::Mapping *mapping_of(void *ptr) override;
    ObjectHeader *scan_header_containing(void *ptr) override;

    void set_size_class(int cls);
    int get_size_class(void) const { return size_class; }
    size_t get_object_size(void) const { return object_size; }


    // Compact the page, moving no object `held` holds. Returns how many moved.
    long compact(bool (*held)(alaska::Mapping *) = nullptr);
    // Run through the page and validate as much info as possible w/ asserts.
    void validate(void);

    long object_capacity(void) const { return this->capacity; }



    long bump_age(void); // Return the number of objects bumped.

    float fragmentation(void) override {
      auto extent = object_extent();
      if (extent == 0) return 0.0f;
      return 1.0f - ((float)num_free_in_bump_allocator() / (float)extent);
    }


    // How many free slots are there? (We return an estimate!)
    // NOTE: freelist slots count even when the bump pointer is exhausted — without this,
    // pages with freed slots get stranded in m_recent_full and new pages are allocated
    // instead of reusing them.
    inline size_t available(void) override {
      size_t bump = num_free_in_bump_allocator() * object_size;
      if (bump > 0) return bump;
      return freelist.has_any_free() ? object_size : 0;
    }

    inline long num_free_in_bump_allocator(void) const {
      return (((uintptr_t)objects_end - (uintptr_t)bump_next) / object_size);
    }

    size_t committed(void) { return (uintptr_t)bump_next - (uintptr_t)objects_start; }

    inline auto &get_freelist(void) { return freelist; }

   private:
    struct SizePageBlock {
      ObjectHeader header;
      SizePageBlock *next;

      inline void setNext(SizePageBlock *n) { next = n; }
      inline SizePageBlock *getNext(void) const { return next; }
      inline void markFreed(void) {}
      inline void markAllocated(void) {}
    };
    ShardedFreeList<SizePageBlock> freelist;


    long extend(long count);

    void *alloc_slow(const alaska::Mapping &m, alaska::AlignedSize size);

    inline void release_local(ObjectHeader *h) {
      freelist.free_local(h);
      h->handle_id = 0;
    }

    inline void release_remote(ObjectHeader *h) {
      freelist.free_remote(h);
      h->handle_id = 0;
    }

    inline bool is_allocated(ObjectHeader *h) { return h->handle_id != 0; }

    // The header of the allocated object whose bytes (not its header) hold `ptr`.
    inline ObjectHeader *header_containing(void *ptr) {
      size_t real_size = object_size + sizeof(ObjectHeader);
      uintptr_t p = (uintptr_t)ptr, start = (uintptr_t)objects_start;
      if (p < start || p >= (uintptr_t)bump_next) return nullptr;
      auto *h = (ObjectHeader *)(start + (p - start) / real_size * real_size);
      if (p < (uintptr_t)h->data() || !is_allocated(h)) return nullptr;
      return h;
    }

    // An internal-ish number which represents the extent of objects
    // which have been bump allocated in this allocator so far.
    inline long object_extent(void) {
      return ((off_t)bump_next - (off_t)objects_start) / object_size;
    }
    ////////////////////////////////////////////////

    int size_class;      // The size class of this page
    size_t object_size;  // The byte size of the size class of this page (saves a load)
    long capacity;       // how many objects + headers fit into this page



    void *objects_start;  // The start of the object memory
    void *objects_end;    // The end of the object memory (exclusive)
    void *bump_next;      // The next object to be bump allocated.

    // SizedAllocator allocator;

    ObjectHeader *ind_to_header(long ind) {
      size_t real_size = object_size + sizeof(ObjectHeader);
      return (ObjectHeader *)((char *)this->memory + (ind * real_size));
    }

    long header_to_ind(ObjectHeader *h) {
      size_t real_size = object_size + sizeof(ObjectHeader);
      return ((char *)h - (char *)this->memory) / real_size;
    }
  };


  inline void *SizedPage::object_base(void *ptr) {
    auto *h = header_containing(ptr);
    return h ? h->data() : nullptr;
  }

  inline size_t SizedPage::size_of(void *ptr) {
    auto *h = header_containing(ptr);
    return h ? h->object_size() : 0;
  }

  // Null unless the slot names this object back: a stub_malloc object has a
  // placeholder mapping.
  inline alaska::Mapping *SizedPage::mapping_of(void *ptr) {
    auto *h = header_containing(ptr);
    if (h == nullptr) return nullptr;
    auto *m = h->get_mapping();
    return (m != nullptr && m->get_pointer() == h->data()) ? m : nullptr;
  }


  // header_containing for a conservative scan, which may run while another
  // thread allocates from or frees to the page, or sets it up for its class: each
  // field read once, and the header kept within the page's own memory, whatever
  // they say. Whether it is allocated, and to whom, the caller checks.
  // Async-signal-safe: no lock, no write.
  inline ObjectHeader *SizedPage::scan_header_containing(void *ptr) {
    size_t osize = __atomic_load_n(&object_size, __ATOMIC_RELAXED);
    uintptr_t start = (uintptr_t)__atomic_load_n(&objects_start, __ATOMIC_RELAXED);
    uintptr_t bump = (uintptr_t)__atomic_load_n(&bump_next, __ATOMIC_RELAXED);
    uintptr_t lo = (uintptr_t)memory, hi = lo + alaska::page_size, p = (uintptr_t)ptr;
    if (osize == 0 || start < lo || bump > hi || p < start || p >= bump) return nullptr;
    size_t real_size = osize + sizeof(ObjectHeader);
    auto *h = (ObjectHeader *)(start + (p - start) / real_size * real_size);
    if (p < (uintptr_t)h->data()) return nullptr;
    return h;
  }


  inline bool SizedPage::release_local(const alaska::Mapping &m, void *ptr) {
    auto header = alaska::ObjectHeader::from(ptr);
    release_local(header);
    return true;
  }


  inline bool SizedPage::release_remote(const alaska::Mapping &m, void *ptr) {
    auto header = alaska::ObjectHeader::from(ptr);
    release_remote(header);
    return true;
  }



}  // namespace alaska
