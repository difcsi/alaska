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


#include <sys/mman.h>
#include <string.h>
#include <alaska/Logger.hpp>
#include <alaska/Heap.hpp>
#include "alaska/HeapPage.hpp"
#include "alaska/HugeObjectAllocator.hpp"
#include "alaska/LocalityPage.hpp"
#include "alaska/SizeClass.hpp"
#include "alaska/utils.h"
#include <alaska/ThreadCache.hpp>
#include <alaska/EventCounters.hpp>


namespace alaska {


  PageManager::PageManager(void) {
    auto prot = PROT_READ | PROT_WRITE;
    auto flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
    this->heap = mmap(NULL, alaska::heap_size, prot, flags, -1, 0);
    ALASKA_ASSERT(
        this->heap != MAP_FAILED, "Failed to allocate the heap's backing memory. Aborting.");

    // Set the bump allocator to the start of the heap.
    this->bump = this->heap;
    this->end = (void *)((uintptr_t)this->heap + alaska::heap_size);

    // Initialize the free list w/ null, so the first allocation is a simple bump.
    this->free_list = nullptr;

    log_debug("PageManager: Heap allocated at %p", this->heap);
  }

  PageManager::~PageManager() {
    log_debug("PageManager: Deallocating heap at %p", this->heap);
    munmap(this->heap, alaska::heap_size);
  }


  void *PageManager::alloc_page(void) {
    ck::scoped_lock lk(this->lock);  // TODO: don't lock.


    if (this->free_list != nullptr) {
      // If we have a free page, pop it off the free list and return it.
      FreePage *fp = this->free_list;
      this->free_list = fp->next;
      log_trace("PageManager: reusing free page at %p", fp);
      alloc_count++;
      return (void *)fp;
    }

    // If we don't have a free page, we need to allocate a new one with the bump allocator.
    // The heap is a reservation of heap_size: past its end there is no page to give,
    // and the allocation that wanted one fails, as malloc fails.
    if (unlikely(this->bump >= this->end)) {
      static int said = 0;
      if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
        fprintf(stderr,
            "alaska: the heap of objects under %zu bytes is full (%zu MiB), so allocations of "
            "them fail. Fix: build the runtime with a larger heap: -DHEAP_SIZE_SHIFT_FACTOR=<odd "
            "n> in CMAKE_C_FLAGS and CMAKE_CXX_FLAGS (now %lu)\n",
            (size_t)alaska::huge_object_thresh, alaska::heap_size >> 20,
            (unsigned long)alaska::heap_size_shift_factor);
      return nullptr;
    }
    void *page = this->bump;
    log_trace("PageManager: bumping to %p", this->bump);
    this->bump = (void *)((uintptr_t)this->bump + alaska::page_size);

    log_trace("PageManager: end = %p", this->end);

    alloc_count++;

    return page;
  }

  void PageManager::free_page(void *page) {
    // check that the pointer is within the heap and early return if it is not
    if (unlikely(page < this->heap || page >= this->end)) {
      return;
    }

    ck::scoped_lock lk(this->lock);  // TODO: don't lock.

    // cast the page to a FreePage to store metadata in.
    FreePage *fp = (FreePage *)page;

    // Super simple: push to the free list.
    fp->next = this->free_list;
    this->free_list = fp;

    alloc_count--;
  }


  static void *allocate_page_table(void) {
    return alaska_internal_calloc(1LU << bits_per_pt_level, sizeof(void *));
  }

  HeapPageTable::HeapPageTable(void *heap_start)
      : heap_start(heap_start) {
    // Allocate the root of the page table. The subsequent mappings will be allocated on demand.
    root = (alaska::HeapPage ***)allocate_page_table();
  }
  HeapPageTable::~HeapPageTable() {
    // Free all the entries.
  }



  alaska::HeapPage *HeapPageTable::get(void *page) {
    auto *p = walk(page);
    if (p == nullptr) return nullptr;
    return *p;
  }
  alaska::HeapPage *HeapPageTable::get_unaligned(void *addr) {
    uintptr_t heap_offset = (uintptr_t)addr - (uintptr_t)heap_start;
    uintptr_t page_ind = heap_offset / alaska::page_size;
    void *page = (void *)((uintptr_t)heap_start + page_ind * alaska::page_size);

    auto *p = walk(page);
    if (p == nullptr) return nullptr;
    return *p;
  }

  void HeapPageTable::set(void *page, alaska::HeapPage *hp) { *walk(page) = hp; }


  alaska::HeapPage **HeapPageTable::walk(void *vpage) {
    // `page` here means the offset from the start of the heap.
    uintptr_t page_off = (uintptr_t)vpage - (uintptr_t)heap_start;
    // Extrac the page number (just an index into the page table structure)
    off_t page_number = page_off >> alaska::page_shift_factor;

    if (unlikely((uint64_t)page_number > (uint64_t)(1LU << (bits_per_pt_level * 2)))) {
      return NULL;
    }

    // Gross math here. Can't avoid it.
    // Effectively, we are using the bits in the page number to index into two-level page table
    // structure in the exact same way that we would on a real x86_64 system's page table.
    off_t ind1 = page_number & pt_level_mask;
    off_t ind2 = (page_number >> bits_per_pt_level) & pt_level_mask;

    log_debug(
        "HeapPageTable: walk(%p) -> pn: %lu, inds: (%zu, %zu)", vpage, page_number, ind1, ind2);

    // Grab the entry from the root page table.
    HeapPage **pt1 = root[ind1];
    // It is null, allocate a new entry and set it.
    if (unlikely(pt1 == nullptr)) {
      // If the first level page table entry is null, we need to allocate a new page table.
      pt1 = (HeapPage **)allocate_page_table();
      root[ind1] = pt1;
    }

    return &pt1[ind2];
  }




  // A granule is a word: every size class is a whole number of words and every object starts
  // aligned, so a granule lies in exactly one object of a sized page.
  static constexpr long hold_shift = 3;
  static constexpr size_t hold_words_per_page = (alaska::page_size >> hold_shift) / 64;

  HoldMap::HoldMap(void *heap_start)
      : heap_start((uintptr_t)heap_start) {
    bits = (uint64_t *)mmap_alloc(alaska::heap_size >> hold_shift >> 3);
    dirty = (uint8_t *)mmap_alloc(alaska::heap_size >> alaska::page_shift_factor);
  }

  HoldMap::~HoldMap(void) {
    mmap_free(bits, alaska::heap_size >> hold_shift >> 3);
    mmap_free(dirty, alaska::heap_size >> alaska::page_shift_factor);
  }

  // The bit goes in before the page's byte, and clear() takes the byte before it wipes the bits,
  // so a bit is never left set on a page whose byte is not.
  void HoldMap::hold_granule(uintptr_t off) {
    uintptr_t g = off >> hold_shift;
    __atomic_fetch_or(&bits[g / 64], 1LU << (g % 64), __ATOMIC_SEQ_CST);
    long p = off >> alaska::page_shift_factor;
    if (!__atomic_load_n(&dirty[p], __ATOMIC_SEQ_CST)) {
      __atomic_store_n(&dirty[p], 1, __ATOMIC_SEQ_CST);
    }
    long h = __atomic_load_n(&high_page, __ATOMIC_RELAXED);
    while (p > h and not __atomic_compare_exchange_n(
                         &high_page, &h, p, true, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
    }
  }

  void HoldMap::hold(void *addr) {
    uintptr_t off = (uintptr_t)addr - heap_start;
    if (off < alaska::heap_size) hold_granule(off);
    if (off - 1 < alaska::heap_size) hold_granule(off - 1);
  }

  bool HoldMap::held(void *start, size_t size) const {
    uintptr_t off = (uintptr_t)start - heap_start;
    if (size == 0 or off >= alaska::heap_size) return false;
    uintptr_t last_off = off + size - 1;
    if (!__atomic_load_n(&dirty[off >> alaska::page_shift_factor], __ATOMIC_SEQ_CST) and
        !__atomic_load_n(&dirty[last_off >> alaska::page_shift_factor], __ATOMIC_SEQ_CST))
      return false;
    uintptr_t last = last_off >> hold_shift;
    for (uintptr_t g = off >> hold_shift; g <= last; g = (g | 63) + 1) {
      uint64_t w = __atomic_load_n(&bits[g / 64], __ATOMIC_RELAXED) >> (g % 64);
      if (w != 0 and (uintptr_t)__builtin_ctzll(w) <= last - g) return true;
    }
    return false;
  }

  void HoldMap::clear(void) {
    long h = __atomic_load_n(&high_page, __ATOMIC_SEQ_CST);
    for (long p = 0; p <= h; p++) {
      if (__atomic_exchange_n(&dirty[p], 0, __ATOMIC_SEQ_CST))
        memset(bits + p * hold_words_per_page, 0, hold_words_per_page * sizeof(uint64_t));
    }
  }


  ////////////////////////////////////
  Heap::Heap(alaska::Configuration &config)
      : pm()
      , pt(pm.get_start())
      , holds(pm.get_start())
      , huge_allocator(config.huge_strategy) {
    log_debug("Heap: Initialized heap");
  }

  Heap::~Heap(void) {}

  SizedPage *Heap::get_sizedpage(size_t size, ThreadCache *owner) {
    ck::scoped_lock lk(this->lock);  // TODO: don't lock.
    int cls = alaska::size_to_class(size);
    auto &mag = this->size_classes[cls];
    // Look for a sized page in the magazine with at least one allocation space available.
    // TODO: it would be smart to adjust this requirement dynamically based on the allocation
    // request.
    auto *p = this->find_or_alloc_page<SizedPage>(mag, owner, 1, [&](auto p) {
      p->set_size_class(cls);
    });
    return p;
  }


  LocalityPage *Heap::get_localitypage(size_t size_requirement, ThreadCache *owner) {
    ck::scoped_lock lk(this->lock);  // TODO: don't lock.
    auto *p = this->find_or_alloc_page<LocalityPage>(
        locality_pages, owner, size_requirement, [](auto *p) {
        });
    return p;
  }


  void Heap::put_page(SizedPage *page) {
    // Return a SizedPage back to the global (unowned) heap.
    ck::scoped_lock lk(this->lock);  // TODO: don't lock.
    page->set_owner(nullptr);
  }


  void Heap::put_page(LocalityPage *page) {
    // Return a SizedPage back to the global (unowned) heap.
    ck::scoped_lock lk(this->lock);  // TODO: don't lock.
    page->set_owner(nullptr);
  }


#define out(...) fprintf(stream, __VA_ARGS__)
  void Heap::dump(FILE *stream) {
    out("========== HEAP DUMP ==========\n");

    for (int cls = 0; cls < alaska::num_size_classes; cls++) {
      auto &mag = size_classes[cls];
      if (mag.size() == 0) continue;

      out("sc %d: %zu heaps\n", cls, mag.size());


      unsigned long page_ind = 0;
      mag.foreach ([&](HeapPage *hp) {
        SizedPage *sp = static_cast<SizedPage *>(hp);
        int id = -1;
        auto owner = sp->get_owner();
        if (owner != NULL) {
          id = owner->get_id();
        }
        out("SizedPage %016zx-%016zx owner:%3d avail:%7zu\n", (uintptr_t)sp->start(),
            (uintptr_t)sp->end(), id, sp->available());
        page_ind++;
        if (page_ind > mag.size()) return false;
        return true;
      });
    }
  }


#undef O


  void Heap::dump_html(FILE *stream) {
    auto dump_page = [&](auto page) {
      if (page == NULL) return true;
      fprintf(stream, "<tr>");
      fprintf(stream, "<td>%p</td>", page);
      fprintf(stream, "<td>");
      page->dump_html(stream);
      fprintf(stream, "</tr>\n");
      return true;
    };

    locality_pages.foreach (dump_page);
    // for (auto &mag : size_classes)
    //   mag.foreach (dump_page);
  }


  void Heap::dump_json(FILE *stream) {
    fprintf(stream, "{\"pages\": [");
    for (off_t i = 0; true; i++) {
      auto page = pt.get(pm.get_page(i));
      if (page == NULL) break;
      if (i != 0) fprintf(stream, ",");
      page->dump_json(stream);
    }
    fprintf(stream, "]}");
  }

  void Heap::collect() {
    ck::scoped_lock lk(this->lock);


    // TODO:
  }


  long Heap::compact_sizedpages(void) {
    size_t bytes_saved = 0;
    long c = 0;
    for (auto &mag : size_classes) {
      mag.foreach ([&](SizedPage *sp) {
        long moved = sp->compact(&holds);
        c += moved;
        bytes_saved += moved * sp->get_object_size();
        return true;
      });
    }
#if ALASKA_ENABLE_EVENT_COUNTERS
    // Record a compaction event whenever this pass actually relocated objects,
    // so the figure-7 sweep can count both passes and total objects moved.
    if (c > 0) alaska::events::compaction_event((uint64_t)c);
#endif
    return c;
  }

  long Heap::compact_locality_pages(void) {
    long c = 0;
    printf("Utilizations:\n");
    long total_wasted = 0;
    long total_time = 0;
    locality_pages.foreach ([&](LocalityPage *lp) {
      int compaction_iterations = 0;
      auto start = alaska_timestamp();
      if (lp->utilization() < 0.8) {
        while (lp->compact(&holds) != 0) {
          compaction_iterations++;
        }
      }
      auto end = alaska_timestamp();
      total_time += (end - start);

      float u = lp->utilization();
      size_t wasted = lp->heap_size() * (1 - u);
      total_wasted += wasted;

      printf("%p - %8f   waste: %5lukb   %4d iters in %9luns\n", lp, u, wasted / 1024,
          compaction_iterations, (end - start));
      return true;
    });
    printf("Total wastage: %lukb\n", total_wasted / 1024);
    printf("Tool %fms\n", total_time / 1000.0 / 1000.0);
    return c;
  }


  long Heap::jumble(void) {
    long c = 0;
    for (auto &mag : size_classes) {
      mag.foreach ([&](SizedPage *sp) {
        c += sp->jumble();
        return true;
      });
    }
    return c;
  }


  void *mmap_alloc(size_t bytes) {
    auto prot = PROT_READ | PROT_WRITE;
    auto flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
    // round bytes up to 4096
    bytes = (bytes + 4095) & ~4095;
    void *ptr = mmap(NULL, bytes, prot, flags, -1, 0);
    // A request the kernel refuses (more than the address space, an rlimit) is
    // the caller's to fail, as malloc fails it.
    if (ptr == MAP_FAILED) return nullptr;
    return ptr;
  }

  void mmap_free(void *ptr, size_t bytes) {
    // round bytes up to 4096
    bytes = (bytes + 4095) & ~4095;
    munmap(ptr, bytes);
  }



}  // namespace alaska
