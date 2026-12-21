/*
 * This file is part of the Alaska Handle-Based Memory Management System
 *
 * Copyright (c) 2023, Nick Wanninger <ncw@u.northwestern.edu>
 * Copyright (c) 2023, The Constellation Project
 * All rights reserved.
 *
 * This is free software.  You are permitted to use, redistribute,
 * and modify it as specified in the file "LICENSE".
 */

#pragma once

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <sys/types.h>
#include <alaska/utils.h>
#include <alaska/list_head.h>
#include <alaska/liballoc.h>
#include <alaska/config.h>
#include <alaska/Logger.hpp>
#include <alaska/EventCounters.hpp>

#include <ck/utility.h>



#include <fcntl.h>
#include <unistd.h>
#include <string.h>
static void show_string(const char *msg) { write(1, msg, strlen(msg)); }


#define HANDLE_ADDRSPACE __attribute__((address_space(1)))

// Force a handle to remain live -- in a register or stack slot the barrier's conservative scan
// (mark_registers_conservative + mark_conservative_range) covers -- up to this point, so an object
// libalaska is touching through a raw backing pointer derived from it stays pinned across a
// stop-the-world barrier. libalaska is NOT PinTracking-instrumented, so unlike compiled app code
// (which materializes handles into localPinSet) it must keep handles alive by hand.
// Place this AFTER the last use of the raw pointer derived from `h`; 
// This is needed to prevent compiler optimizations from eliminating the handle copy
// the compiler then keeps `h` live across the whole span. No-op codegen (empty asm), but the clobber blocks dead-store elimination of `h`.
//
// Runtime C++ may hold an object's raw backing address across a point where a barrier can stop it
// only under the thread cache's lock (with_barrier takes every tc lock before signalling), with the
// world stopped, with the handle in an alaska::Hold, or kept live by this macro where the thread
// cannot be parked in a system call in between (see Hold). A raw address the program hands out is
// the program's to pin; one the runtime hands out (to liballocs) is the runtime's to hold.
#define ALASKA_KEEP_HANDLE_ALIVE(h) __asm__ __volatile__("" : : "r"((void *)(h)) : "memory")

namespace alaska {
  // Keep a handle's object in place while runtime C++ uses its raw address. The handle sits in a
  // stack slot from here to the end of the scope, where the barrier's scan finds and holds it
  // however the thread was stopped: a thread parked in a system call liballocs trapped is scanned
  // from the stack pointer systrap saved, without its registers, so a handle kept live only in a
  // register (ALASKA_KEEP_HANDLE_ALIVE) is not found there. PinTracking's pin cells do the same
  // for compiled code. The program's pin bit (alaska_pin) is left as it is.
  class Hold {
   public:
    explicit Hold(void *handle)
        : slot(handle) {
      __atomic_signal_fence(__ATOMIC_SEQ_CST);
    }
    ~Hold() {
      __atomic_signal_fence(__ATOMIC_SEQ_CST);
      slot = nullptr;
    }
    Hold(const Hold &) = delete;
    Hold &operator=(const Hold &) = delete;

   private:
    void *volatile slot;
  };
}  // namespace alaska

// Fwd decl stuff
namespace alaska {
  class Mapping;
}

extern "C" {
// src/translate.cpp
void *alaska_encode(alaska::Mapping *m, off_t offset);
void *alaska_translate_escape(void *ptr);
void *alaska_translate(void *ptr);
void alaska_release(void *ptr);
void *alaska_ensure_present(alaska::Mapping *m);

// This thread's stack, [alaska_stack_bottom, alaska_stack_top), recorded when it joins the
// barrier (rt/barrier.cpp); 0 until then. The refcount barriers count no slot in it.
extern __attribute__((tls_model("initial-exec"))) __thread uintptr_t alaska_stack_bottom;
extern __attribute__((tls_model("initial-exec"))) __thread uintptr_t alaska_stack_top;
}

namespace alaska {

  extern long translation_hits;
  extern long translation_misses;

  // The barrier's holds: one bit per handle-table slot, set for every handle a
  // stopped thread has (see HandleTable::hold). Kept apart from the mapping's
  // pinned bit, which is the program's own (alaska_pin), so that a barrier
  // letting go of its handles never takes a program's pin away.
  extern uint64_t *barrier_holds;
  extern uintptr_t barrier_holds_base;
  extern size_t barrier_holds_slots;

  using handle_id_t = uint64_t;


  class Mapping {
   private:
    // Represent the fact that a handle is just a pointer w/ "important bit patterns"
    // as a simple union.
    //
    // Layout: the backing pointer lives in the *low* 47 bits so that it never
    // overlaps the pinned/invl/swap flags in the top three bits. (A userspace
    // pointer only ever uses the low 47 bits -- the lower half of a 48-bit
    // address space -- so 47 bits round-trips it exactly.) Keeping the pointer
    // and the flags disjoint is essential: an earlier layout packed a 48-bit
    // `value` into the high bits, so storing a heap pointer above 2^45 silently
    // flipped the invl/pinned bits, corrupting is_free()/is_pinned()/get_pointer().
    // The reference count occupies the bits between the pointer and the flags.
    union {
      struct {
        uint64_t value : 47;     // bits  0-46: the base pointer (offset added later)
        uint64_t refcount : 14;  // bits 47-60: reference count
        uint64_t pinned : 1;     // bit  61: this handle is pinned currently
        uint64_t invl : 1;       // bit  62: this handle is not mapped (ptr is a free list)
        uint64_t swap : 1;       // bit  63: this handle is swapped
      } rc __attribute__((packed));
      struct {
        uint64_t misc : 61;   // Some kind of extra info (usually just a pointer)
        uint64_t pinned : 1;  // If this handle is pinned currently.
        uint64_t invl : 1;    // This handle is not mapped. ptr is a free list
        uint64_t swap : 1;    // This handle is swapped
      } alt __attribute__((packed));
    };
  public:

   ALASKA_INLINE void *get_pointer(void) const {
      // The pointer occupies the low bits verbatim; the flags/refcount above it
      // are not part of the address.
      return (void *)(uint64_t)this->rc.value;
    }

    ALASKA_INLINE void *get_pointer_fast(void) const {
      return (void *)(uint64_t)this->rc.value;
    }

    inline void invalidate(void) {
#ifdef __riscv
      // Fence *before* the handle invalidation.
      __asm__ volatile("fence" ::: "memory");
      __asm__ volatile("csrw 0xc4, %0" ::"rK"((uint64_t)handle_id()) : "memory");
#endif
    }

    // Bit layout of the packed 8-byte word (see the union above):
    //   value  : bits  0-46   pointer (47 bits)
    //   misc   : bits  0-60   free-list link (alt view, 61 bits)
    //   refcnt : bits 47-60   reference count
    //   pinned : bit  61
    //   invl   : bit  62
    //   swap   : bit  63
    // Every writer below mutates this word with an atomic RMW/store so it never
    // tears against the concurrent refcount CAS (Runtime.cpp) or a barrier
    // handler flipping `pinned` from another thread. Readers on the hot path
    // (get_pointer/is_free) stay plain loads -- a naturally-aligned 8-byte read
    // is atomic on the supported targets, as the original code already relied on.
    static constexpr uint64_t kValueMask = (1ULL << 47) - 1;   // bits 0-46
    static constexpr uint64_t kMiscMask = (1ULL << 61) - 1;    // bits 0-60
    static constexpr uint64_t kPinnedBit = 1ULL << 61;
    static constexpr uint64_t kInvlBit = 1ULL << 62;
    // bit 63 (the otherwise-unused `swap` flag): a HINT, maintained by the refcount
    // runtime, that this handle is currently in the zero-refcount set (the nullcount
    // bitmap). It lets alaska_inc_refcount skip the nullcount clear when the handle
    // was never added -- the dominant case for allocate-and-store workloads. The
    // bitmap remains the source of truth; the reclaim path re-validates every entry,
    // so a drifted hint can never cause a wrong free.
    static constexpr uint64_t kOnNullcountBit = 1ULL << 63;

    void set_pointer(void *ptr) {
      // Write the pointer (low 47 bits) and clear invl, preserving refcount and
      // the pinned/swap flags via a CAS over the whole word.
      auto *w = reinterpret_cast<uint64_t *>(this);
      uint64_t old = __atomic_load_n(w, __ATOMIC_RELAXED);
      uint64_t neu;
      do {
        neu = old;
        neu = (neu & ~kValueMask) | ((uint64_t)ptr & kValueMask);
        neu &= ~kInvlBit;
      } while (!__atomic_compare_exchange_n(
          w, &old, neu, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
      invalidate();
    }


    // Get the next mapping in the free list. Returns NULL
    // if this isn't a free handle
    alaska::Mapping *get_next(void) {
      if (is_free()) return NULL;
      return (alaska::Mapping *)(uint64_t)alt.misc;
    }

    void set_next(alaska::Mapping *next) {
      // Free-list link: misc(bits 0-60)=next, invl set, everything else cleared.
      // Equivalent to the old reset()+misc/invl writes but as one atomic store.
      uint64_t neu = ((uint64_t)next & kMiscMask) | kInvlBit;
      __atomic_store_n(reinterpret_cast<uint64_t *>(this), neu, __ATOMIC_RELEASE);
      invalidate();
    }


    bool is_free(void) const { return alt.invl; }


    // Pinned by the program, or held by a barrier: either keeps it in place.
    bool is_pinned(void) const {
      uint64_t w = __atomic_load_n(
          reinterpret_cast<uint64_t *>(const_cast<Mapping *>(this)), __ATOMIC_ACQUIRE);
      return (w & kPinnedBit) != 0 || is_held();
    }
    bool is_held(void) const {
      uint64_t *bm = __atomic_load_n(&barrier_holds, __ATOMIC_ACQUIRE);
      size_t i = ((uintptr_t)this - barrier_holds_base) / sizeof(Mapping);
      if (bm == nullptr || i >= barrier_holds_slots) return false;
      return (__atomic_load_n(&bm[i / 64], __ATOMIC_ACQUIRE) >> (i % 64)) & 1;
    }
    void set_pinned(bool to) {
      auto *w = reinterpret_cast<uint64_t *>(this);
      if (to) {
        __atomic_fetch_or(w, kPinnedBit, __ATOMIC_ACQ_REL);
      } else {
        __atomic_fetch_and(w, ~kPinnedBit, __ATOMIC_ACQ_REL);
      }
    }

    // Nullcount membership hint (see kOnNullcountBit). Relaxed: it is only a hint
    // read by the refcount fast path; the nullcount bitmap plus the reclaim
    // re-validation provide the actual correctness. Set/cleared by the refcount
    // runtime in lockstep with the bitmap set/clear; cleared for free by
    // reset()/set_next() (a fresh/recycled slot is never in the set).
    bool is_on_nullcount(void) const {
      uint64_t w = __atomic_load_n(
          reinterpret_cast<uint64_t *>(const_cast<Mapping *>(this)), __ATOMIC_RELAXED);
      return (w & kOnNullcountBit) != 0;
    }
    void set_on_nullcount(bool to) {
      auto *w = reinterpret_cast<uint64_t *>(this);
      if (to) {
        __atomic_fetch_or(w, kOnNullcountBit, __ATOMIC_RELAXED);
      } else {
        __atomic_fetch_and(w, ~kOnNullcountBit, __ATOMIC_RELAXED);
      }
    }


    void reset(void) {
      // Clear everything: pointer, refcount, and flags. One atomic store so a
      // freed/recycled mapping starts clean without tearing a concurrent reader.
      __atomic_store_n(reinterpret_cast<uint64_t *>(this), 0ULL, __ATOMIC_RELEASE);
      invalidate();
    }

#if ALASKA_ENABLE_REFCOUNT
    // The reference count occupies bits 47-60 (14 bits) of the packed 8-byte word.
    // Mutation must be a CAS over the *whole* word: the collector reads refcounts
    // and the barrier handler flips the pinned bit (61) while mutators run, so a
    // plain bitfield ++/-- (a non-atomic RMW of the whole word) would tear against
    // a concurrent set_pinned()/set_pointer()/reset(). These are defined inline in
    // the header (rather than out-of-line in Runtime.cpp) so the compiler-inserted
    // increment barrier can inline the CAS instead of emitting a cross-library call
    // -- the increment runs on every heap pointer store (see RefcountInc).
    static constexpr unsigned kRefcountShift = 47;
    static constexpr uint64_t kRefcountMaxField = (1ULL << 14) - 1;            // 0x3FFF
    static constexpr uint64_t kRefcountFieldMask = kRefcountMaxField << kRefcountShift;

    // Atomically increment the reference count and return the new value.
    //
    // ORDERING: relaxed. A strong-reference increment needs only atomicity, not
    // synchronization -- the caller already holds a live reference to this handle
    // (it is storing that very pointer), so a happens-before edge keeping the object
    // alive already exists and the increment publishes nothing other code reads
    // (this is exactly why std::shared_ptr increments use memory_order_relaxed). The
    // whole-word CAS still prevents tearing against a concurrent set_pinned/
    // set_pointer regardless of ordering, and a stale relaxed load just loses the CAS
    // and retries. Decrement keeps ACQ_REL: the dec-to-zero must synchronize-with the
    // reclaimer. On x86 this is a no-op (lock cmpxchg is a full barrier); on the
    // weak-memory targets (ARM/RISC-V) it drops real acquire/release fences.
    ALASKA_INLINE int inc_refcount(void) {
      auto *w = reinterpret_cast<uint64_t *>(this);
      uint64_t old = __atomic_load_n(w, __ATOMIC_RELAXED);
      uint64_t neu;
      uint64_t nc;
      do {
        uint64_t rc = (old >> kRefcountShift) & kRefcountMaxField;
        nc = (rc + 1) & kRefcountMaxField;  // wrap like the old 14-bit bitfield did
        neu = (old & ~kRefcountFieldMask) | (nc << kRefcountShift);
      } while (!__atomic_compare_exchange_n(
          w, &old, neu, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
#if ALASKA_ENABLE_EVENT_COUNTERS
      // Counted at the single refcount-mutation point so the tally captures every
      // increment: compiler-inserted handle writes AND the allocator's birth/death
      // bumps (HandleSlab::alloc/release_*).
      alaska::events::inc_refcount_event();
#endif
#if ALASKA_ENABLE_CACHE_PROBE
      alaska::events::probe_mapping_line(reinterpret_cast<uintptr_t>(this));
#endif
      return (int)nc;
    }

#if ALASKA_ENABLE_CYCLE_COLLECTION
    // Increment for the inserted store barrier in GC builds. Identical to inc_refcount()
    // but folds the nullcount-hint clear into the SAME whole-word CAS: on a 0->1
    // transition (resurrection of a zero-refcount handle) with the on-nullcount hint set,
    // kOnNullcountBit is cleared in `neu` and *resurrected is set so the caller can drop
    // the (separate) nullcount bitmap entry out of line. The hint is tested on `old`,
    // already loaded by the CAS -- no second atomic load like the old
    // `&& is_on_nullcount()` gate did on every first store.
    ALASKA_INLINE int inc_refcount_gc(bool *resurrected) {
      auto *w = reinterpret_cast<uint64_t *>(this);
      uint64_t old = __atomic_load_n(w, __ATOMIC_RELAXED);
      uint64_t neu;
      uint64_t nc;
      bool res;
      do {
        uint64_t rc = (old >> kRefcountShift) & kRefcountMaxField;
        nc = (rc + 1) & kRefcountMaxField;  // wrap like the old 14-bit bitfield did
        neu = (old & ~kRefcountFieldMask) | (nc << kRefcountShift);
        res = (nc == 1) && (old & kOnNullcountBit);
        if (res) neu &= ~kOnNullcountBit;
      } while (!__atomic_compare_exchange_n(
          w, &old, neu, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
#if ALASKA_ENABLE_EVENT_COUNTERS
      alaska::events::inc_refcount_event();
#endif
#if ALASKA_ENABLE_CACHE_PROBE
      alaska::events::probe_mapping_line(reinterpret_cast<uintptr_t>(this));
#endif
      *resurrected = res;
      return (int)nc;
    }
#endif

    // Atomically decrement the reference count and return the new value.
    ALASKA_INLINE int dec_refcount(void) {
      auto *w = reinterpret_cast<uint64_t *>(this);
      uint64_t old = __atomic_load_n(w, __ATOMIC_ACQUIRE);
      uint64_t neu;
      uint64_t nc;
      do {
        uint64_t rc = (old >> kRefcountShift) & kRefcountMaxField;
        nc = (rc - 1) & kRefcountMaxField;  // wrap like the old 14-bit bitfield did
        neu = (old & ~kRefcountFieldMask) | (nc << kRefcountShift);
      } while (!__atomic_compare_exchange_n(
          w, &old, neu, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
#if ALASKA_ENABLE_EVENT_COUNTERS
      alaska::events::dec_refcount_event();
#endif
#if ALASKA_ENABLE_CACHE_PROBE
      alaska::events::probe_mapping_line(reinterpret_cast<uintptr_t>(this));
#endif
      return (int)nc;
    }

    // Get the current reference count.
    ALASKA_INLINE uint64_t get_refcount(void) {
      uint64_t w = __atomic_load_n(reinterpret_cast<uint64_t *>(this), __ATOMIC_ACQUIRE);
      return (w >> kRefcountShift) & kRefcountMaxField;
    }

    // Atomically add `n` to the reference count and return the new value. The batched
    // apply of deferred increments (ThreadCache::drain_inc, the Levanoni-Petrank path):
    // one whole-word CAS applies a whole coalesced run instead of `n` separate
    // inc_refcount() CASes. Same RELAXED ordering rationale as inc_refcount (a strong-ref
    // increment publishes nothing; the CAS only prevents tearing against set_pinned/
    // set_pointer, and during the world-stopped drain nothing races it anyway). Wraps mod
    // 2^14 exactly like inc_refcount, so applying a deferred run reproduces the eager
    // result bit for bit. Deliberately carries NO event-counter / cache-probe call: those
    // fire at the drain_inc apply site so the probe models the post-sort sweep, not here.
    ALASKA_INLINE int add_refcount(int n) {
      auto *w = reinterpret_cast<uint64_t *>(this);
      uint64_t old = __atomic_load_n(w, __ATOMIC_RELAXED);
      uint64_t neu;
      uint64_t nc;
      do {
        uint64_t rc = (old >> kRefcountShift) & kRefcountMaxField;
        nc = (rc + (uint64_t)n) & kRefcountMaxField;
        neu = (old & ~kRefcountFieldMask) | (nc << kRefcountShift);
      } while (!__atomic_compare_exchange_n(
          w, &old, neu, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
      return (int)nc;
    }
#endif


    // Encode a handle into the representation used in the
    // top-half of a handle encoding
    ALASKA_INLINE uint64_t encode(void) const {
      auto out = (uint64_t)((uint64_t)this >> ALASKA_SQUEEZE_BITS);
      return out;
    }

    ALASKA_INLINE handle_id_t handle_id(void) const {
      uint64_t out = ((uint64_t)encode() << ALASKA_SIZE_BITS);
      return (out & ~(1UL << 63)) >> ALASKA_SIZE_BITS;
    }

    // Encode a mapping into a handle that can be later translated by
    // compiler-inserted means.
    ALASKA_INLINE void *to_handle(uint32_t offset = 0) const {
      // The table ensures the m address has bit 32 set. This meaning
      // decoding just checks is a 'is the top bit set?'
      uint64_t out = ((uint64_t)encode() << ALASKA_SIZE_BITS) + offset;
      // printf("encode %p %zu -> %p\n", this, offset, out);
      return (void *)out;
    }

    static void *translate(void *handle) {
      auto h = alaska::Mapping::from_handle_safe(handle);
      if (h == nullptr) return handle;
      return h->get_pointer();
    }

    // Extract an encoded mapping out of the bits of a handle. WARNING: this function does not
    // perform any checking, and will blindly translate any pointer regardless of if it really
    // contains a handle internally.
    static ALASKA_INLINE alaska::Mapping *from_handle(void *handle) {
      return (alaska::Mapping *)((uint64_t)handle >> (ALASKA_SIZE_BITS - ALASKA_SQUEEZE_BITS));
    }

    // Extract an encoded mapping out of the bits of a handle. This variant of the function
    // will first check if the pointer provided is a handle. If it is not, this method will
    // return null.
    static ALASKA_INLINE alaska::Mapping *from_handle_safe(void *ptr) {
      if (alaska::Mapping::is_handle(ptr)) {
        return alaska::Mapping::from_handle(ptr);
      }
      // Return null if the pointer is not really a handle
      return nullptr;
    }

    // Check if a pointer is a handle or not (is the top bit is set?)
    static ALASKA_INLINE bool is_handle(void *ptr) {
      return (int64_t)ptr < 0;  // This is quicker than shifting and masking :)
    }

    // Fast conservative-scan pre-filter. from_handle decodes a word as `word >> (SIZE-SQUEEZE)`
    // (29), so a word can only name a REAL, 8-byte-aligned mapping slot if (a) its handle/sign bit
    // is set AND (b) the three bits that become the decoded pointer's low (alignment) bits -- i.e.
    // bits [29,31] of the word -- are clear. One mask test rejects ~15/16 of arbitrary stack/
    // register words before any handle-table load or Runtime::get(). NECESSARY, NOT SUFFICIENT:
    // a caller that passes this must still run HandleTable::is_live_handle (bounds + is_free +
    // backing) -- a freed slot's raw free-list link is aligned and in-range but must be rejected.
    // Real handles are never filtered: an object offset < 2^29 leaves bits [29,31] zero.
    static ALASKA_INLINE bool could_be_aligned_handle(void *ptr) {
      constexpr unsigned kShift = ALASKA_SIZE_BITS - ALASKA_SQUEEZE_BITS;
      constexpr uintptr_t kAlignBits = (uintptr_t)(sizeof(alaska::Mapping) - 1) << kShift;
      constexpr uintptr_t kSignBit = 1ULL << 63;
      return ((uintptr_t)ptr & (kSignBit | kAlignBits)) == kSignBit;
    }
  };


  static_assert(sizeof(alaska::Mapping) == 8,
                "Mapping must be 8 bytes to fit in a handle. Please fix this.");

  // runtime.cpp
  extern void record_translation_info(bool hit);



  // Construct an array of length `length` with default constructors
  template <typename T>
  T *make_object_array(size_t length) {
    // Allocate raw memory for the object
    auto ptr = (T *)alaska_internal_calloc(length, sizeof(T));

    for (size_t i = 0; i < length; i++) {
      // Use placement new to construct the object in the allocated memory
      ::new (ptr + i) T();
    }
    return ptr;
  }
  // Construct an array of length `length` with default constructors
  template <typename T>
  void delete_object_array(T *array, size_t length) {
    for (size_t i = 0; i < length; i++) {
      // call dtor
      array[i].~T();
    }
    alaska_internal_free((void *)array);
  }



  class InternalHeapAllocated {
   public:
    void *operator new(size_t size) { return alaska_internal_malloc(size); }
    void operator delete(void *ptr) { alaska_internal_free(ptr); }
  };

}  // namespace alaska
