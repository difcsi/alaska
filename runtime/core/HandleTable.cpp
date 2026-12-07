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
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#include "alaska/utils.h"
#endif


#include <alaska/HandleTable.hpp>
#include <alaska/ThreadCache.hpp>
#include <alaska/Logger.hpp>
#include <alaska/HeapPage.hpp>
#include <ck/lock.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>



namespace alaska {

  uint64_t *barrier_holds = nullptr;
  uintptr_t barrier_holds_base = 0;
  size_t barrier_holds_slots = 0;

  // Every slot a handle can name, as far as 2^31 of them (256 MiB of bits,
  // reserved, touched only where holds are set).
  static size_t holds_reach(uintptr_t table_start) {
    size_t slots = table_start / sizeof(alaska::Mapping);
    return slots < (1UL << 31) ? slots : (1UL << 31);
  }


  //////////////////////
  // Handle Table
  //////////////////////
  HandleTable::HandleTable(const alaska::Configuration &config) {
    // We allocate a handle table to a fixed location. If that allocation fails,
    // we know that another handle table has already been allocated. Since we
    // don't have exceptions in this runtime we will just abort.

    uintptr_t table_start = config.handle_table_location;
    m_capacity = HandleTable::initial_capacity;

    // Attempt to allocate the initial memory for the table.
    m_table = (Mapping *)mmap((void *)table_start, m_capacity * HandleTable::slab_size,
        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);

    // Validate that the table was allocated
    ALASKA_ASSERT(
        m_table != MAP_FAILED, "failed to allocate handle table. Maybe one is already allocated?");


    log_debug("handle table successfully allocated to %p with initial capacity of %lu", m_table,
        m_capacity);

    size_t slots = holds_reach(table_start);
    void *bm = mmap(NULL, slots / 8, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    ALASKA_ASSERT(bm != MAP_FAILED, "failed to reserve the barrier's holds");
    barrier_holds_base = (uintptr_t)m_table;
    barrier_holds_slots = slots;
    __atomic_store_n(&barrier_holds, (uint64_t *)bm, __ATOMIC_RELEASE);
  }

  HandleTable::~HandleTable() {
    uint64_t *bm = __atomic_exchange_n(&barrier_holds, nullptr, __ATOMIC_ACQ_REL);
    if (bm != nullptr) munmap(bm, barrier_holds_slots / 8);
    // Release the handle table back to the OS
    int r = munmap(m_table, m_capacity * HandleTable::slab_size);
    if (r < 0) {
      log_error("failed to release handle table memory to the OS");
    } else {
      log_debug("handle table memory released to the OS");
    }


    for (auto &slab : m_slabs) {
      log_trace("deleting slab %p (idx: %lu)", slab, slab->idx);
      delete (slab);
    }
  }


  bool HandleTable::grow() {
    auto new_cap = m_capacity * HandleTable::growth_factor;
    // Scale the capacity of the handle table
    log_debug("Growing handle table. New capacity: %lu, old: %lu", new_cap, m_capacity);

    // Grow the mmap region, in place: handles name its slots by address. The kernel
    // may refuse (a limit on address space or committed memory, or something mapped
    // just past it); then there is no new slot to give, and the allocation that
    // wanted one fails, as malloc fails.
    void *t = mremap(
        m_table, m_capacity * HandleTable::slab_size, new_cap * HandleTable::slab_size, 0, m_table);
    if (t == MAP_FAILED) {
      static int said = 0;
      if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
        fprintf(stderr,
            "alaska: the handle table cannot grow from %lu to %lu MiB (%s), so allocations of "
            "objects under %zu bytes fail. Fix: raise the process's address-space limit "
            "(ulimit -v) or the system's commit limit, or keep %p onwards unmapped\n",
            (unsigned long)(m_capacity * HandleTable::slab_size) >> 20,
            (unsigned long)(new_cap * HandleTable::slab_size) >> 20, strerror(errno),
            (size_t)alaska::huge_object_thresh,
            (void *)((uintptr_t)m_table + m_capacity * HandleTable::slab_size));
      return false;
    }

    m_capacity = new_cap;
    return true;
  }

  HandleSlab *HandleTable::fresh_slab(ThreadCache *new_owner) {
    ck::scoped_lock lk(this->lock);

    slabidx_t idx = m_slabs.size();
    log_trace("Allocating a new slab at idx %d", idx);

    if (idx >= this->capacity()) {
      log_debug("New slab requires more capacity in the table");
      if (not grow()) return nullptr;
    }

    // Allocate a new slab using the system allocator.
    // auto *sl = alaska::make_object<HandleSlab>(*this, idx);
    auto *sl = new HandleSlab(*this, idx);
    if (do_mlock) sl->mlock();
    sl->set_owner(new_owner);

    // Add the slab to the list of slabs and return it
    m_slabs.push(sl);

#ifdef __riscv
    auto max_handle = (uint64_t)m_slabs.size() * HandleTable::slab_capacity;
    __asm__ volatile("csrw 0xc5, %0" ::"rK"(max_handle) : "memory");
#endif

    return sl;
  }


  HandleSlab *HandleTable::new_slab(ThreadCache *new_owner) {
    {
      ck::scoped_lock lk(this->lock);

      // TODO: PERFORMANCE BAD HERE. POP FROM A LIST!
      for (auto *slab : m_slabs) {
        log_trace("Attempting to allocate from slab %p (idx %lu)", slab, slab->idx);
        if (slab->get_owner() == nullptr && slab->allocator.num_free() > 0) {
          slab->set_owner(new_owner);
          return slab;
        }
      }
    }

    return fresh_slab(new_owner);
  }


  HandleSlab *HandleTable::get_slab(slabidx_t idx) {
    ck::scoped_lock lk(this->lock);

    log_trace("Getting slab %d", idx);
    if (idx >= (slabidx_t)m_slabs.size()) {
      log_trace("Invalid slab requeset!");
      return nullptr;
    }
    return m_slabs[idx];
  }

  slabidx_t HandleTable::mapping_slab_idx(Mapping *m) const {
    auto byte_distance = (uintptr_t)m - (uintptr_t)m_table;
    return byte_distance / HandleTable::slab_size;
  }



  void HandleTable::dump(FILE *stream) {
    ck::scoped_lock lk(this->lock);

    // Dump the handle table in a nice debug output
    log_info("Handle Table:\n");
    log_info(" - Size: %zu bytes\n", m_capacity * HandleTable::slab_size);
    for (auto *slab : m_slabs) {
      slab->dump(stream);
    }
  }


  bool HandleTable::valid_handle(Mapping *m) const {
    // A real handle slot is base + slot*sizeof(Mapping), and base (m_table) is 8-aligned, so any
    // genuine mapping pointer is 8-byte aligned. The conservative stack/register scanners
    // (barrier record_handle, refcount word_is_live_handle) feed ARBITRARY words here via
    // Mapping::from_handle (word >> 29), which for a false positive can land MISALIGNED inside the
    // table. Without this check such a word passes, and set_pinned's `lock or (1<<61)` then does a
    // MISALIGNED 8-byte atomic OR whose high byte spills into the ADJACENT mapping word -- flipping
    // bit 13 of a live neighbor's backing pointer (the intermittent binarytrees SIGSEGV). Real
    // handles are never rejected: the object offset lives in the low bits, so word>>29 stays aligned.
    if ((uintptr_t)m & (sizeof(alaska::Mapping) - 1)) return false;
    return mapping_slab_idx(m) < (slabidx_t)m_slabs.size();
  }

  HandleTable::HandleCensus HandleTable::census_handles() {
    ck::scoped_lock lk(this->lock);

    HandleCensus census;
    // Walk every slot of every slab. A never-allocated slot is zeroed and a
    // freed slot is on the free list (invl set / refcount cleared); both have
    // is_free() == false only when live, so the free check isolates real handles.
    for (auto *slab : m_slabs) {
      Mapping *start = get_slab_start(slab->idx);
      Mapping *end = get_slab_end(slab->idx);
      for (Mapping *m = start; m < end; m++) {
        if (m->is_free()) continue;
        // A never-allocated slot is all zero -> is_free() (invl bit) is also 0,
        // so distinguish a live handle by its non-null backing pointer.
        if (m->get_pointer() == nullptr) continue;
        census.total++;
#if ALASKA_ENABLE_REFCOUNT
        if (m->get_refcount() != 0) census.nonzero_refcount++;
#endif
      }
    }
    return census;
  }

  void HandleTable::hold(Mapping *m, bool to) {
    size_t i = ((uintptr_t)m - barrier_holds_base) / sizeof(Mapping);
    // Past the reservation, the pin bit has to do, as it once did for all.
    if (barrier_holds == nullptr || i >= barrier_holds_slots) return (void)m->set_pinned(to);
    uint64_t bit = 1UL << (i % 64);
    if (to)
      __atomic_fetch_or(&barrier_holds[i / 64], bit, __ATOMIC_ACQ_REL);
    else
      __atomic_fetch_and(&barrier_holds[i / 64], ~bit, __ATOMIC_ACQ_REL);
  }

  void HandleTable::put(Mapping *m, alaska::ThreadCache *owner) {
    log_trace("Putting handle %p", m);
    // Validate that the handle is in this table
    ALASKA_ASSERT(mapping_slab_idx(m) < (slabidx_t)m_slabs.size(),
        "attempted to put a handle into the wrong table")
    // A handle freed while held (a barrier's own frees) is skipped by the unpin,
    // which only sees live handles: the next one in this slot starts unheld.
    if (m->is_held()) hold(m, false);

    // Get the slab that the handle is in
    auto *slab = m_slabs[mapping_slab_idx(m)];
    if (slab->is_owned_by(owner)) {
      slab->release_local(m);
    } else {
      slab->release_remote(m);
    }
  }



  //////////////////////
  // Handle Slab Queue
  //////////////////////
  void HandleSlabQueue::push(HandleSlab *slab) {
    slab->current_queue = this;

    // Initialize
    if (head == nullptr and tail == nullptr) {
      head = tail = slab;
    } else {
      tail->next = slab;
      slab->prev = tail;
      tail = slab;
    }
  }

  HandleSlab *HandleSlabQueue::pop(void) {
    if (head == nullptr) return nullptr;

    auto *slab = head;
    head = head->next;
    if (head != nullptr) {
      head->prev = nullptr;
    } else {
      tail = nullptr;
    }
    slab->prev = slab->next = nullptr;
    slab->current_queue = nullptr;
    return slab;
  }


  void HandleSlabQueue::remove(HandleSlab *slab) {
    if (slab->prev != nullptr) {
      slab->prev->next = slab->next;
    } else {
      head = slab->next;
    }

    if (slab->next != nullptr) {
      slab->next->prev = slab->prev;
    } else {
      tail = slab->prev;
    }

    slab->prev = slab->next = nullptr;

    slab->current_queue = nullptr;
  }




  //////////////////////
  // Handle Slab
  //////////////////////

  HandleSlab::HandleSlab(HandleTable &table, slabidx_t idx)
      : table(table)
      , idx(idx) {
    auto start = table.get_slab_start(idx);
    allocator.configure(start, sizeof(alaska::Mapping), HandleTable::slab_capacity);
  }



  Mapping *HandleSlab::alloc(void) {
    auto *m = (Mapping *)allocator.alloc();

    if (unlikely(m == nullptr)) return nullptr;
    update_state();
    return m;
  }

  void HandleSlab::release_remote(Mapping *m) {
    allocator.release_remote(m);
    update_state();
  }

  void HandleSlab::release_local(Mapping *m) {
    allocator.release_local(m);
    update_state();
  }


  void HandleSlab::mlock(void) {
    auto start = table.get_slab_start(idx);
    ::mlock((void *)start, sizeof(alaska::Mapping) * HandleTable::slab_capacity);
  }

  void HandleSlab::update_state() {}


  void HandleSlab::dump(FILE *stream) {
    log_info("Slab %4zu | ", idx);
    log_info("st %d | ", state);

    auto owner = this->get_owner();
    log_info("owner: %4d | ", owner ? owner->get_id() : -1);
    log_info("free %4zu | ", allocator.num_free());
    log_info("\n");
  }
}  // namespace alaska
