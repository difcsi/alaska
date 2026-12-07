/*
 * This file is part of the Alaska Handle-Based Memory Management System
 *
 * Stackscan "present" side bitmap -- see alaska/handles/gc_bitmaps.hpp.
 *
 * One bit per handle-table slot, marking handles found on a thread's stack
 * during a stop-the-world barrier. The reclamation pass (see refcount.cpp,
 * reclaim_dead_handles) frees a zero-refcount handle only if its present bit is
 * clear (not on any stack). present_clear runs on the barrier thread before the
 * barrier; present_mark runs in the barrier signal handler on each participating
 * thread (atomic OR, async-signal-safe); present_test runs in the barrier
 * callback while the world is stopped.
 */

#include <alaska/handles/gc_bitmaps.hpp>
#include <alaska/core/Runtime.hpp>
#include <alaska/handles/HandleTable.hpp>
#include <ck/lock.h>
#include <alaska/util/NoStop.hpp>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

namespace alaska::gc {

  unsigned long g_mark_count = 0;  // diagnostic: total present_mark calls that hit

  namespace {

    // One flat bitmap, one bit per handle-table slot.
    struct Bitmap {
      uint64_t *words = nullptr;  // preallocated; never realloc'd while a scan runs
      size_t nwords = 0;          // allocated word count
      size_t nbits = 0;           // active bit capacity for this cycle
      uintptr_t base = 0;         // handle-table base captured at clear() time
    };

    Bitmap g_present;
    Bitmap g_held;

    // Number of mapping slots the handle table can currently address.
    inline size_t table_slot_count(void) {
      auto &ht = alaska::Runtime::get().handle_table;
      return ht.capacity() * alaska::HandleTable::slab_capacity;
    }

    // As the nullcount bitmap's (below): any table the process will reach.
    constexpr size_t kBitmapSlots() {
      return alaska::HandleTable::handle_count + 1 < (1UL << 28) ? alaska::HandleTable::handle_count + 1
                                                                 : 1UL << 28;
    }

    // Zero a bitmap to cover the current table capacity. Runs before the barrier
    // signals anyone. dev-rc: the storage is reserved once, for the largest table
    // (MAP_NORESERVE: only the words a table reaches are ever touched), and never
    // freed: a straggler of a failed barrier may still be marking into it, and
    // nothing is allocated here.
    void clear(Bitmap &b) {
      if (b.words == nullptr) {
        b.nwords = (kBitmapSlots() + 63) / 64;
        void *mem = mmap(nullptr, b.nwords * sizeof(uint64_t), PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        ALASKA_ASSERT(mem != MAP_FAILED, "failed to reserve a barrier bitmap");
        b.words = (uint64_t *)mem;
      }
      auto &ht = alaska::Runtime::get().handle_table;
      b.base = (uintptr_t)ht.get_base();
      size_t need_bits = table_slot_count();
      if (need_bits > b.nwords * 64) need_bits = b.nwords * 64;
      // What the last barrier may have marked, and what this one may.
      size_t was_bits = __atomic_load_n(&b.nbits, __ATOMIC_RELAXED);
      size_t bits = was_bits > need_bits ? was_bits : need_bits;
      memset(b.words, 0, (bits + 63) / 64 * sizeof(uint64_t));
      // Publish the new bit capacity last, after base is in place, so a concurrent
      // mark() either sees the old (cleared) state or the new one.
      __atomic_store_n(&b.nbits, need_bits, __ATOMIC_RELEASE);
    }

    // Flat slot index of a mapping, or -1 if outside the cycle's bitmap. A
    // mapping from a slab that grew mid-cycle lands out of range and is treated
    // conservatively (mark no-ops; test reports "present").
    inline long slot_index(const Bitmap &b, alaska::Mapping *m) {
      uintptr_t p = (uintptr_t)m;
      uintptr_t base = b.base;
      size_t nbits = __atomic_load_n(&b.nbits, __ATOMIC_ACQUIRE);
      if (p < base) return -1;
      size_t idx = (p - base) / sizeof(alaska::Mapping);
      if (idx >= nbits) return -1;
      return (long)idx;
    }

    inline void mark(Bitmap &b, alaska::Mapping *m) {
      long i = slot_index(b, m);
      if (i < 0) return;  // out of range: conservatively un-markable this cycle
      uint64_t *word = &b.words[(size_t)i >> 6];
      uint64_t bit = 1ULL << ((size_t)i & 63);
      __atomic_fetch_or(word, bit, __ATOMIC_RELEASE);
    }

    // Out-of-range slots report `true` so the collector never frees a handle it
    // could not represent this cycle.
    inline bool test(const Bitmap &b, alaska::Mapping *m) {
      long i = slot_index(b, m);
      if (i < 0) return true;
      uint64_t word = __atomic_load_n(&b.words[(size_t)i >> 6], __ATOMIC_ACQUIRE);
      return (word >> ((size_t)i & 63)) & 1;
    }

  }  // namespace

  void present_clear(void) { clear(g_present); }
  void present_mark(alaska::Mapping *m) {
    if (slot_index(g_present, m) >= 0) __atomic_fetch_add(&g_mark_count, 1, __ATOMIC_RELAXED);
    mark(g_present, m);
  }
  bool present_test(alaska::Mapping *m) { return test(g_present, m); }

  void held_clear(void) { clear(g_held); }
  void held_mark(alaska::Mapping *m) { mark(g_held, m); }
  bool held_test(alaska::Mapping *m) { return test(g_held, m); }

  // --- Nullcount bitmap -------------------------------------------------------
  // Unlike g_present (resized + zeroed every barrier on the barrier thread), this
  // bitmap is persistent and mutated by application threads at any time. We give it
  // a single, fixed allocation so set/clear never race a resize: the handle-table
  // base never moves (HandleTable::grow remaps in place), and we reserve enough bits
  // up front for any table the process will reach. MAP_NORESERVE keeps the resident
  // cost to just the words actually touched, so the large virtual reservation is
  // free in practice.
  namespace {
    // 2^28 slots -> 2^28/8 = 32 MiB of virtual address space, covering 2^28 / 2^18
    // = 1Ki of dev's 2 MiB slabs (~268M handles), or the whole table if it can
    // address fewer (HandleTable::handle_count). Out-of-range handles (a table that
    // grew past this) fall back to "untracked": set/clear no-op, so such a
    // handle is simply never bitmap-reclaimed -- safe, just a missed reclaim.
    constexpr size_t kNullcountSlots = alaska::HandleTable::handle_count + 1 < (1UL << 28)
                                           ? alaska::HandleTable::handle_count + 1
                                           : 1UL << 28;

    struct NullcountBitmap {
      uint64_t *words = nullptr;  // published once, then never moved
      size_t nwords = 0;
      size_t nbits = 0;
      uintptr_t base = 0;  // handle-table base, captured at init (fixed thereafter)
    };
    NullcountBitmap g_nullcount;
    ck::mutex g_nullcount_init_lock;

    inline void nullcount_init(void) {
      if (likely(__atomic_load_n(&g_nullcount.words, __ATOMIC_ACQUIRE) != nullptr)) return;
      alaska::NoStopRegion ns;  // a decrement in the barrier may init it too
      ns.acquire(g_nullcount_init_lock);
      if (g_nullcount.words != nullptr) {  // lost the race; already up
        g_nullcount_init_lock.unlock();
        return;
      }
      auto &ht = alaska::Runtime::get().handle_table;
      g_nullcount.base = (uintptr_t)ht.get_base();
      g_nullcount.nbits = kNullcountSlots;
      g_nullcount.nwords = (kNullcountSlots + 63) / 64;
      void *mem = mmap(nullptr, g_nullcount.nwords * sizeof(uint64_t), PROT_READ | PROT_WRITE,
          MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
      ALASKA_ASSERT(mem != MAP_FAILED, "failed to reserve the nullcount bitmap");
      // Publish last: a racing reader either sees null (and inits) or the live array.
      __atomic_store_n(&g_nullcount.words, (uint64_t *)mem, __ATOMIC_RELEASE);
      g_nullcount_init_lock.unlock();
    }

    inline long nullcount_slot(alaska::Mapping *m) {
      uintptr_t p = (uintptr_t)m;
      if (p < g_nullcount.base) return -1;
      size_t idx = (p - g_nullcount.base) / sizeof(alaska::Mapping);
      if (idx >= g_nullcount.nbits) return -1;
      return (long)idx;
    }

    // Only the slots the handle table currently spans can ever be set, so a scan
    // need not walk the whole (mostly-zero) NORESERVE reservation. This keeps the
    // bitmap scan O(table size) -- comparable to the hashmap iterating its entries
    // -- instead of O(2^28). The barrier thread reads capacity() with the world
    // stopped, so no lock is needed.
    inline size_t nullcount_active_words(void) {
      if (g_nullcount.words == nullptr) return 0;
      auto &ht = alaska::Runtime::get().handle_table;
      size_t active_slots = (size_t)ht.capacity() * alaska::HandleTable::slab_capacity;
      size_t aw = (active_slots + 63) / 64;
      return aw < g_nullcount.nwords ? aw : g_nullcount.nwords;
    }
  }  // namespace

  void nullcount_reserve(void) { nullcount_init(); }

  void nullcount_bm_set(alaska::Mapping *m) {
    nullcount_init();
    long i = nullcount_slot(m);
    if (i < 0) return;
    __atomic_fetch_or(&g_nullcount.words[(size_t)i >> 6], 1ULL << ((size_t)i & 63), __ATOMIC_RELEASE);
  }

  void nullcount_bm_clear(alaska::Mapping *m) {
    if (__atomic_load_n(&g_nullcount.words, __ATOMIC_ACQUIRE) == nullptr) return;
    long i = nullcount_slot(m);
    if (i < 0) return;
    __atomic_fetch_and(
        &g_nullcount.words[(size_t)i >> 6], ~(1ULL << ((size_t)i & 63)), __ATOMIC_RELEASE);
  }

  void nullcount_bm_collect(ck::vec<alaska::Mapping *> &out) {
    uint64_t *words = __atomic_load_n(&g_nullcount.words, __ATOMIC_ACQUIRE);
    if (words == nullptr) return;
    size_t scan = nullcount_active_words();
    for (size_t w = 0; w < scan; w++) {
      uint64_t bits = __atomic_load_n(&words[w], __ATOMIC_ACQUIRE);
      while (bits) {
        size_t b = __builtin_ctzll(bits);
        bits &= bits - 1;  // clear lowest set bit
        size_t idx = w * 64 + b;
        out.push((alaska::Mapping *)(g_nullcount.base + idx * sizeof(alaska::Mapping)));
      }
    }
  }

  size_t nullcount_bm_count(void) {
    uint64_t *words = __atomic_load_n(&g_nullcount.words, __ATOMIC_ACQUIRE);
    if (words == nullptr) return 0;
    size_t scan = nullcount_active_words();
    size_t n = 0;
    for (size_t w = 0; w < scan; w++)
      n += __builtin_popcountll(__atomic_load_n(&words[w], __ATOMIC_ACQUIRE));
    return n;
  }

}  // namespace alaska::gc

// --- C entry points ---------------------------------------------------------
extern "C" {

ALASKA_EXPORT void alaska_gc_present_clear(void) { alaska::gc::present_clear(); }
ALASKA_EXPORT void alaska_gc_present_mark(void *handle) {
  auto *m = alaska::Mapping::from_handle_safe(handle);
  if (m) alaska::gc::present_mark(m);
}
ALASKA_EXPORT int alaska_gc_present_test(void *handle) {
  auto *m = alaska::Mapping::from_handle_safe(handle);
  return m ? (int)alaska::gc::present_test(m) : 1;  // non-handle: conservatively present
}

ALASKA_EXPORT unsigned long alaska_gc_present_mark_count(void) {
  return __atomic_load_n(&alaska::gc::g_mark_count, __ATOMIC_RELAXED);
}

}  // extern "C"
