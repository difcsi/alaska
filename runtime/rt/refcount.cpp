#include <ck/vec.h>
#include <alaska/alaska.hpp>
#include <alaska/Runtime.hpp>
#include <alaska/ThreadCache.hpp>
#include <alaska/HeapPage.hpp>
#include <alaska/gc_bitmaps.hpp>
#include <alaska/EventCounters.hpp>
#include <alaska/NoStop.h>
#if ALASKA_ENABLE_LIBALLOCS
#include <alaska/liballocs_allocator.h>
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#if ALASKA_REFCOUNT_FREE_TYPED
#include <alaska/SizedPage.hpp>
#include <alaska/liballocs_allocator.h>
#include <alaska/typed_layout.h>
#endif

namespace alaska::gc { extern unsigned long g_mark_count; }

// Handles whose reference count has reached zero are tracked in a lock-free side
// bitmap -- one bit per handle-table slot (see alaska::gc::nullcount_bm_*). dec->0
// sets the bit, inc->1 / free clears it, and the in-barrier reclaim scans it.
//
// This replaced an earlier nullcount_map hashmap guarded by a SIGUSR2-masked lock.
// An A/B showed the bitmap an order of magnitude cheaper on the refcount hot path --
// a single atomic OR vs. a lock plus two pthread_sigmask syscalls per dec->0 -- with
// byte-for-byte identical reclamation, so the hashmap was removed. Because set/clear
// are single atomic ops the bitmap can never be read
// torn (unlike a hashmap mid-rehash), so a mutator the barrier parks mid-update is
// harmless and the reclaim scan needs no lock and never has to skip a cycle.

static inline void nullcount_update(void* ptr, bool add) {
  auto *m = alaska::Mapping::from_handle_safe(ptr);
  if (m == nullptr) return;
  // Keep the per-Mapping on-nullcount hint (Mapping::kOnNullcountBit) in lockstep
  // with the bitmap, so the inlined inc fast path (translate.cpp) knows whether a
  // resurrected handle needs the slow clear without consulting the bitmap.
  if (add) {
    alaska::gc::nullcount_bm_set(m);
    m->set_on_nullcount(true);
  } else {
    alaska::gc::nullcount_bm_clear(m);
    m->set_on_nullcount(false);
  }
}

// Defined in halloc.cpp -- the calling thread's (raw) thread cache.
extern alaska::ThreadCache *get_tc_r(void);

// Defined in init.cpp -- one round of the periodic barrier (alaska_collect_cycles forces one).
namespace alaska { size_t gc_barrier(alaska::ThreadCache &tc, bool collect, bool compact, bool force); }

// The inc/dec barrier fast paths now live in core/translate.cpp (so they inline at
// each store site instead of being a cross-library call); declare them for the few
// in-library callers below (alaska_hfree_dec_children).
extern "C" void alaska_inc_refcount(void *ptr);
extern "C" void alaska_dec_refcount(void *ptr);
extern "C" void alaska_dec_children_from(void *ptr, size_t from);

#if ALASKA_REFCOUNT_FREE_TYPED
// liballocs_export.cpp: the size the object's caller asked for, from its backing.
extern "C" unsigned long alaska_object_requested_size(void *backing);
extern "C" void *alaska_handle_for(void *backing);
// core/translate.cpp: the store barrier's decrement, `ptr` the old value at `slot`.
extern "C" void alaska_dec_refcount_slot(void *ptr, void *slot);
#endif


extern "C" {

/*
  HACK: this is not the most sophisticated way to prevent recursion, but it works for now... 
  
  For some reason, the refcount operations themselves can trigger refcount operations (e.g. if we need to read/write a handle's metadata).
  This shouldn't really happen as alaska functions are supposed to be escaped

  Initial-exec, like alaska_no_stop_depth: read on every dec-on-free and slow-path inc/dec,
  and libalaska's TLS is static already (DF_STATIC_TLS), so this costs a %fs load, not a
  __tls_get_addr call.
*/
static __attribute__((tls_model("initial-exec"))) thread_local bool in_refcount_operation = false;

/**
 * alaska_inc_refcount_nullcount - Slow path of the increment barrier.
 *
 * The FAST path (handle check + the whole-word CAS via Mapping::inc_refcount) is
 * inlined at every store site from core/translate.cpp, so it never calls into this
 * library. It only calls here in the rare case where an incremented handle reaches
 * refcount 1 while still on the zero-refcount nullcount list -- i.e. it was dec'd to
 * 0 earlier and is now resurrected -- in which case it must be dropped from the list
 * so the GC reclaim does not free a now-live handle.
 *
 * The recursion guard prevents a re-entrant refcount op (e.g. an allocator
 * birth-bump triggered while updating GC metadata) from recursively re-entering
 * this slow path. (The fast path never re-enters -- it is a pure CAS -- so the
 * guard only needs to wrap this slow path.)
 */
__attribute__((section("$__ALASKA__refcount")))
void alaska_inc_refcount_nullcount(void *ptr) {
#if ALASKA_ENABLE_CYCLE_COLLECTION
  if (in_refcount_operation) return;
  in_refcount_operation = true;
  nullcount_update(ptr, /*add=*/false);
  in_refcount_operation = false;
#endif
}

#if ALASKA_ENABLE_DEFER_RC
/**
 * alaska_defer_inc - Append an increment to the calling thread's deferred-RC log.
 *
 * The increment barrier (alaska_inc_refcount, in translate.cpp) routes here in a deferred build
 * (ALASKA_ENABLE_DEFER_RC, the *-defer preset) instead of doing the scattered handle-table CAS on
 * its hot path. We append the target mapping to this thread's preallocated log
 * (ThreadCache::defer_inc), to be applied in a FIFO batch at the barrier (ThreadCache::drain_inc).
 * On log overflow (or before a thread cache exists) we fall back to an eager increment so no
 * increment is ever lost -- correctness never depends on the buffer having room.
 *
 * Sectioned like the rest of the refcount runtime so the RefcountInc pass never instruments it.
 * Counters: defer_inc tallies rc_deferred; this eager fallback's inc_refcount tallies incref as
 * usual; the drain tallies rc_applied + incref.
 */
__attribute__((section("$__ALASKA__refcount")))
void alaska_defer_inc(alaska::Mapping *m) {
  auto *tc = get_tc_r();
  if (likely(tc != nullptr && tc->defer_inc(m))) return;  // appended -> applied at the barrier
  // Overflow / no thread cache: apply eagerly (rare). Mirror the inc fast path's nullcount
  // resurrection fixup so a GC build stays correct on this path too.
#if ALASKA_ENABLE_CYCLE_COLLECTION
  bool resurrected;
  m->inc_refcount_gc(&resurrected);
  if (resurrected) alaska_inc_refcount_nullcount(m->to_handle());
#else
  m->inc_refcount();
#endif
}
#endif  // ALASKA_ENABLE_DEFER_RC

/**
 * alaska_dec_refcount_slow - Slow path of the decrement barrier.
 *
 * The FAST path (handle check + the whole-word CAS via Mapping::dec_refcount) is
 * inlined at every overwrite site from core/translate.cpp, so it never calls into
 * this library -- in particular the dominant case of decrementing a freshly-zeroed
 * (null) slot before a first store returns inline. This routes a just-decremented
 * handle to the GC: onto the zero-refcount nullcount list (count hit 0) or, if
 * still positive, into the cycle collector's candidate set. Only built/reached in
 * GC builds; a plain refcount build just tracks counts and never reclaims.
 *
 * The recursion guard prevents a re-entrant refcount op (e.g. an allocator bump
 * while updating GC metadata) from recursively re-entering this slow path. (The
 * fast path never re-enters -- it is a pure CAS.)
 */
__attribute__((section("$__ALASKA__refcount")))
void alaska_dec_refcount_slow(void *ptr, int new_count) {
#if ALASKA_ENABLE_CYCLE_COLLECTION
  // A barrier can stop the thread between the fast path's decrement and here (this is unmanaged
  // code), and its deferred-free drain frees a handle that decrement took to 0 and puts the slot
  // back on the handle free list. Recheck the handle where no barrier comes in: set on a free
  // slot, the nullcount hint (bit 63) corrupts the free list's link and the next allocation but
  // one crashes in ShardedFreeList::pop.
  alaska::NoStopRegion ns;
  auto *m = alaska::Mapping::from_handle_safe(ptr);
  if (m == nullptr || !alaska::Runtime::get().handle_table.is_live_handle(m)) {
    in_refcount_operation = false;
    return;
  }
  if (new_count == 0) {
    // Record as a zero-refcount handle for the stackscan reclaim to consider.
    if (m->get_refcount() == 0) nullcount_update(ptr, /*add=*/true);
  } else {
    // The refcount dropped but is still non-zero -- the only situation in which the
    // handle can become the root of a garbage *cycle*, so hand it to the cycle
    // collector as a candidate root (Bacon & Rajan "purple").
    alaska::Runtime::get().cycle_collector.register_candidate(m);
  }
  in_refcount_operation = false;
#endif
}

#if ALASKA_ENABLE_DEFER_RC
/**
 * alaska_defer_dec - Append a decrement to the calling thread's deferred-RC log.
 *
 * The decrement barrier's counterpart of alaska_defer_inc: the target mapping goes on this
 * thread's decrement log (ThreadCache::defer_dec), applied at the barrier after every thread's
 * increments (ThreadCache::drain_dec). Applied eagerly instead, as the eager build does, in a
 * barrier -- the logs have drained by the time dec-on-free (drain_deferred, the reclaim) runs
 * there, so a logged decrement would slip a round, past its handle's free -- and on log overflow
 * or before this thread has a cache; drain_inc puts right what such a decrement does to a count
 * whose increment is still logged. Never forces a barrier to make room: this runs under a thread
 * cache's lock on the dec-on-free bypass (defer_free), and a barrier takes every one of them.
 */
__attribute__((section("$__ALASKA__refcount")))
void alaska_defer_dec(alaska::Mapping *m) {
  if (likely(!alaska::Runtime::get().in_barrier)) {
    auto *tc = get_tc_r();
    if (likely(tc != nullptr && tc->defer_dec(m))) return;  // applied at the barrier
  }
  int new_count = m->dec_refcount();
#if ALASKA_ENABLE_CYCLE_COLLECTION
  alaska_dec_refcount_slow(m->to_handle(), new_count);
#else
  (void)new_count;
#endif
}
#endif  // ALASKA_ENABLE_DEFER_RC

/**
 * alaska_hfree_dec_children - Drop the references an aggregate held, on free.
 *
 * When an object is freed its outgoing handle references die too, so decrement
 * each contained handle's reference count. This is what finally lets refcounts
 * return to zero for handles only reachable through heap containers: without it a
 * stored-once handle is inc'd (on the heap write) but never dec'd, so its count
 * never reaches 0 and refcount/GC reclamation never triggers -- the dominant case
 * in practice.
 *
 * The scan is conservative -- the same word-walk the cycle collector's
 * visit_children uses -- so a word that merely looks like a live handle is treated
 * as one. UNLIKE the cycle collector (which only *trial* decrements and then
 * restores live nodes), this decrement is PERMANENT: a false-positive word could
 * drive a live object's refcount to 0 and have it reclaimed prematurely. That is
 * the inherent hazard of conservative refcount-on-free. Disable at runtime with
 * ALASKA_NO_FREE_DEC. Called from alaska_hfree_now before the backing memory is
 * recycled, while the object is still readable -- OR (the default) from the barrier
 * thread's deferred-free drain (ThreadCache::drain_deferred), which keeps the object
 * alive in a per-thread queue so this scan runs off the freeing thread's hot path (see
 * ThreadCache::defer_free and barrier_thread_func; opt out with ALASKA_NO_FREE_DEC_DEFER).
 */
// True only for a word that decodes to a real, LIVE handle -- the same validation
// the cycle collector's is_collectable uses. The conservative heap scans below feed
// arbitrary memory words here, so the decoded mapping MUST be bounds-checked before it
// is touched: Mapping::from_handle_safe returns a structurally-decoded pointer for ANY
// value whose top (handle) bit is set, which for junk data is a wild pointer that
// inc/dec_refcount would dereference and crash on. HandleTable::is_live_handle does the
// bounds-check (pure pointer arithmetic, no deref) before any field is read.
//
// It uses is_live_handle, NOT valid_handle() + !is_free(): a slot sitting on the handle
// allocator's free list keeps its invl bit clear (its word is a raw next-link), so
// is_free() reports it live and the inc/dec below would CAS-corrupt that link. See
// HandleTable::is_live_handle. (Mirrors CycleCollector::is_collectable.)
static inline bool word_is_live_handle(void *p) {
  // Cheap early-out via the alignment invariant (see Mapping::could_be_aligned_handle): only a
  // sign-bit-set word whose >>29 is 8-aligned can name a real slot -- skip the table load otherwise.
  if (not alaska::Mapping::could_be_aligned_handle(p)) return false;
  auto *m = alaska::Mapping::from_handle(p);
  return alaska::Runtime::get().handle_table.is_live_handle(m);
}

void alaska_hfree_dec_children(void *ptr) { alaska_dec_children_from(ptr, 0); }

// The same for the object's words from `from` on (a shrinking hrealloc: ThreadCache::hrealloc).
void alaska_dec_children_from(void *ptr, size_t from) {
  // DEFAULT ON (opt out with ALASKA_NO_FREE_DEC=1): dropping an aggregate's outgoing
  // handle references on free is required for refcounts to actually reach 0 and be
  // reclaimed (a stored-once handle is otherwise inc'd but never dec'd). It is paired
  // with the compiler's copy scans (__alaska_inc_copied_handles) so memcpy'd references
  // stay balanced. CAVEAT: conservative dec-on-free is UNSOUND for programs that manage
  // memory explicitly with self-referential structures -- an undercounted reference (a
  // missed inc, a conservative false positive) can drive a still-referenced node to 0
  // and have the GC reclaim it (observed as a hang in Olden `health`). Disable there
  // with ALASKA_NO_FREE_DEC=1.
  static int enabled = -1;
  if (enabled < 0) enabled = (getenv("ALASKA_NO_FREE_DEC") != nullptr) ? 0 : 1;
  if (!enabled) return;
  if (ptr == nullptr || in_refcount_operation) return;

  auto *tc = get_tc_r();
  if (tc == nullptr) return;

  // Resolve the object's backing base. For a SIZED handle the base is the mapping's
  // backing pointer; for a HUGE object there is no mapping and `ptr` already IS the raw
  // backing pointer. Handling the huge case matters for correctness: the inc barrier
  // fires on handle stores into a huge object too, so skipping its fields here would
  // leak those children's refcounts (they would never reach 0 / be reclaimed).
  auto *m = alaska::Mapping::from_handle_safe(ptr);
  if (m != nullptr && m->is_free()) return;
  void **words = (m != nullptr) ? (void **)m->get_pointer() : (void **)ptr;
  if (words == nullptr) return;

  size_t size = tc->get_size(ptr);  // get_size resolves huge sizes via the huge allocator
  if (size < sizeof(void *)) return;

#if ALASKA_REFCOUNT_FREE_TYPED
  // The typed free: only the words the object's type marks as pointers, over the size asked
  // for (not the slot's, nor its trailer); an untyped object's none (it leaks its children).
  // A huge object's lookup only now, get_size having found it alaska's and live. Each still
  // passes the live-handle check.
  unsigned long long t0 = alaska_typed_timing() ? alaska_typed_now() : 0;
  alaska::Hold hold(ptr);  // while liballocs is asked for the type
  const alaska_type_layout *l = &alaska_typed_layout_of ? alaska_typed_layout_of(words) : nullptr;
  if (l == nullptr) {
    if (&alaska_typed_free_untyped) alaska_typed_free_untyped();
  } else {
    if (from == 0 && &alaska_typed_free_typed) alaska_typed_free_typed();
    // A huge object's size is the size asked for already.
    size_t bytes = (m != nullptr) ? alaska_object_requested_size(words) : size;
    auto held = [&](size_t i) { return words[i] != nullptr && word_is_live_handle(words[i]); };
    // Before the decrements, which could free one.
    alaska::warn_past_type(*l, bytes, from, bytes / 8, held);
    alaska::for_each_pointer_word(*l, bytes, [&](size_t i) {
      if (i >= from && held(i)) alaska_dec_refcount(words[i]);
    });
  }
  if (t0) alaska_typed_time(ALASKA_TYPED_TIME_FREE, alaska_typed_now() - t0);
#else
  // Only decrement words that are validated live handles -- a raw word that merely
  // has the handle bit set is NOT safe to hand to dec_refcount (see above).
  size_t n = size / sizeof(void *);
  for (size_t i = from; i < n; i++) {
    if (words[i] != nullptr && word_is_live_handle(words[i])) alaska_dec_refcount(words[i]);
  }
#endif
  // `words` is ptr's raw backing, held live across this whole scan. The deferred drain and the
  // in-barrier reclaim run world-stopped and defer_free's bypasses hold the tc lock, so no barrier
  // lands; the inline free (ALASKA_NO_FREE_DEC_DEFER=1) holds no lock, and there keeping ptr's
  // handle live is what stops compaction moving the object out from under `words`.
  ALASKA_KEEP_HANDLE_ALIVE(ptr);
}

#if ALASKA_REFCOUNT_FREE_TYPED
// A copy over [from, to) that decrements nothing there: warned of once a kind, at the first to
// overwrite a live handle (a copy over none leaks none); a load a copy after that.
static void copy_leaks(int what, void **from, void **to) {
  static int said[ALASKA_TYPED_LEAKS];
  if (__atomic_load_n(&said[what], __ATOMIC_RELAXED)) return;
  for (void **w = from; w < to; w++)
    if (*w != nullptr && word_is_live_handle(*w)) {
      __atomic_store_n(&said[what], 1, __ATOMIC_RELAXED);
      if (&alaska_typed_leak) alaska_typed_leak(what);
      return;
    }
}

static void typed_dec_handles_in_range(void *dst, size_t bytes);

// The typed free's decrement for a byte copy into raw `dst` (RefcountInc calls it in place of
// the module's __alaska_dec_handles_in_range, after its inc of the source): the destination's
// old words on the 8-byte grid of [dst, dst + bytes) that its object's type marks, over the
// size asked for, each by the store barrier's decrement (live handles only). It costs the words
// copied, not the object. An untyped object, a global, anything not in alaska's heap: none, a
// leak warned of once; a destination on the thread's stack: none, as the module's scan (its
// slots are not counted); nothing at all without liballocs (warned). The mutator's: the first
// copy into an object may ask liballocs for its type. The caller keeps the destination's handle live past the copy, so
// the object does not move under the walk. Only an address inside the span of the huge objects'
// mappings takes the huge allocator's lock, to find its object. The module calls it only when a
// destination word passes the handle prefilter; ALASKA_TYPED_FREE_STATS=1 times it.
void alaska_typed_dec_handles_in_range(void *dst, size_t bytes) {
  if (!alaska_typed_timing()) return typed_dec_handles_in_range(dst, bytes);
  unsigned long long t0 = alaska_typed_now();
  typed_dec_handles_in_range(dst, bytes);
  alaska_typed_time(ALASKA_TYPED_TIME_COPY, alaska_typed_now() - t0);
}

static void typed_dec_handles_in_range(void *dst, size_t bytes) {
  uintptr_t d = (uintptr_t)dst;
  if (d - alaska_stack_bottom < alaska_stack_top - alaska_stack_bottom) return;
  uintptr_t first = (d + 7) & ~7ULL, last = (d + bytes) & ~7ULL;
  if (first >= last || !alaska::is_initialized()) return;
  void **from = (void **)first, **to = (void **)last;
  // Without liballocs nothing has a type.
  if (!&alaska_liballocs_live || !alaska_liballocs_live())
    return copy_leaks(ALASKA_TYPED_LEAK_COPY_UNTYPED, from, to);
  auto &rt = alaska::Runtime::get();
  void **words;
  size_t size, backing;
  if (alaska::HeapPage *page = rt.heap.pt.get_unaligned(dst)) {
    words = (void **)page->object_base(dst);
    if (words == nullptr) return;  // a free slot
    backing = page->size_of(words);
    size = page->requested_size_of(words);
  } else {
    words = (void **)rt.heap.huge_allocator.object_base(dst);
    if (words == nullptr) return copy_leaks(ALASKA_TYPED_LEAK_COPY_UNOWNED, from, to);
    // A huge object's size asked for, from its header.
    backing = rt.heap.huge_allocator.backing_size_of_base(words);
    size = backing - ALASKA_LIBALLOCS_INSERT_RESERVE;
  }
  // Its trailer from the size in hand: no second lookup. The object is held while liballocs is
  // asked for its type.
  alaska::Hold hold(alaska_handle_for(words));
  const alaska_type_layout *l = alaska_typed_layout_of_sized(words, backing);
  if (l == nullptr) return copy_leaks(ALASKA_TYPED_LEAK_COPY_UNTYPED, from, to);
  size_t lo = (first - (uintptr_t)words) / 8, hi = (last - (uintptr_t)words) / 8;
  alaska::warn_past_type(*l, size, lo, hi,
                         [&](size_t i) { return words[i] != nullptr && word_is_live_handle(words[i]); });
  alaska::for_each_pointer_word(*l, size, lo, hi, [&](size_t i) { alaska_dec_refcount_slot(words[i], &words[i]); });
}
#endif

/**
 * alaska_get_refcount - Get the current reference count of a handle
 * 
 * This function allows users to query the reference count of a handle.
 * It checks if the pointer is actually a handle and returns its refcount.
 * 
 * @param ptr - The potential handle whose refcount should be retrieved
 * @return The refcount if ptr is a valid handle, or 0 if ptr is NULL or not a handle
 */
unsigned long alaska_get_refcount(void *ptr) {
  if (ptr == nullptr) return 0;
  
  // Check if this is actually a handle
  auto mapping = alaska::Mapping::from_handle_safe(ptr);
  if (mapping == nullptr) {
    // Not a handle, return 0
    return 0;
  }
  
  // Get and return the refcount using the mapping's method
  return (unsigned long)mapping->get_refcount();
}

int alaska_nullcount_map_size(){
  return (int)alaska::gc::nullcount_bm_count();
}

void alaska_nullcount_map_foreach(void (*fn)(void* ptr)) {
  ck::vec<alaska::Mapping *> cands;
  alaska::gc::nullcount_bm_collect(cands);
  for (auto *m : cands) fn(m->to_handle());
}

// Copy the current set of zero-refcount handles into `out` (capacity `cap`).
// Returns the *total* number of entries; if that exceeds `cap` the caller should
// grow `out` and call again.
size_t alaska_nullcount_snapshot(void **out, size_t cap) {
  ck::vec<alaska::Mapping *> cands;
  alaska::gc::nullcount_bm_collect(cands);
  size_t n = 0;
  for (auto *m : cands)
    if (n < cap) out[n++] = m->to_handle();
  return cands.size();
}

// Drop a handle from the zero-refcount set. Called by hfree when freeing a handle that
// reached refcount 0: without this the dead handle lingers in the bitmap, and once its
// mapping slot is recycled by a later allocation the reused (live) handle inherits a
// stale "collectable" bit and the stackscan reclaim frees it out from under the mutator.
// Clears the per-Mapping hint too, so the bit and the hint stay in lockstep (see
// nullcount_update).
void alaska_nullcount_forget(void *ptr) {
  auto *m = alaska::Mapping::from_handle_safe(ptr);
  if (m) {
    alaska::gc::nullcount_bm_clear(m);
    m->set_on_nullcount(false);
  }
}

#if ALASKA_ENABLE_CYCLE_COLLECTION
/**
 * alaska_collect_cycles - Run one cycle collection inside Anchorage.
 *
 * Stops the world now, whatever the barrier's minimum interval, and runs the
 * periodic barrier's round in it (init.cpp, gc_barrier) with a trial-deletion
 * cycle collection over the buffered candidate roots and no compaction: the
 * logged counts are applied first and this barrier's roots marked, and the
 * reclaim frees what the collection proved garbage before the world restarts.
 * Returns the number of cycle members freed; 0 if the barrier failed, or with
 * ALASKA_NO_GC_FREE set.
 */
unsigned long alaska_collect_cycles(void) {
  // Make sure this thread has a thread cache *before* entering the barrier:
  // creating one needs locks the barrier already holds.
  auto *tc = get_tc_r();
  return alaska::gc_barrier(*tc, /*collect=*/true, /*compact=*/false, /*force=*/true);
}

// Number of candidate cycle roots currently buffered.
unsigned long alaska_cycle_candidate_count(void) {
  return alaska::Runtime::get().cycle_collector.candidate_count();
}

// Total number of handles reclaimed by the cycle collector so far.
unsigned long alaska_cycles_collected(void) {
  return alaska::Runtime::get().cycle_collector.total_collected();
}
#endif  // ALASKA_ENABLE_CYCLE_COLLECTION
}  // extern "C"


#if ALASKA_ENABLE_CYCLE_COLLECTION
// A lifetime policy of liballocs' other than alaska's holds the object: the GC must NOT
// reclaim it (see alaska/liballocs_allocator.h).
static inline bool held_by_policy(alaska::Mapping *m) {
#if ALASKA_ENABLE_LIBALLOCS
  return &alaska_liballocs_held && alaska_liballocs_held(m->get_pointer());
#else
  (void)m;
  return false;
#endif
}

namespace alaska {

  // Stackscan reclamation, run from barrier_thread_func INSIDE with_barrier (world
  // stopped). Free every zero-refcount handle that the per-thread conservative scan
  // did NOT mark present -- i.e. that is not on any thread's stack. With the world
  // stopped the present set is a perfect snapshot, so a single pass is provably
  // correct (no two-cycle/hazard). Frees via tc.hfree, exactly like
  // CycleCollector::reclaim.
  //
  // The zero-refcount set is the lock-free bitmap (alaska::gc::nullcount_bm_*),
  // mutated only by atomic OR/AND. A mutator the barrier parked mid-update therefore
  // cannot leave it torn (unlike a hashmap mid-rehash), and the world is stopped so
  // no set races this scan -- so unlike the old hashmap path this needs no lock and
  // never has to skip a cycle.
  size_t reclaim_dead_handles(alaska::ThreadCache &tc, size_t *cycle_freed) {
    // DIAGNOSTIC kill-switch (ALASKA_NO_GC_FREE=1): skip the stackscan reclaim entirely. The same
    // env also gates the cycle collector (init.cpp), so NO_GC_FREE disables BOTH world-stopped
    // freers. If a crash that reproduces with it OFF vanishes with it ON, a GC freer is releasing
    // a still-live node (Bug 2); combine with ALASKA_NO_COMPACT to separate reclaim/cycle from
    // compaction. Leaks reclaimable garbage -- diagnostic only.
    static int no_gc_free = -1;
    if (no_gc_free < 0) no_gc_free = (getenv("ALASKA_NO_GC_FREE") != nullptr) ? 1 : 0;
    if (no_gc_free) {
      alaska::Runtime::get().cycle_collector.restore_proven(tc);
      return 0;
    }
    // DIAGNOSTIC dump (ALASKA_RECLAIM_TRACE=1): print every node this pass frees, with the state
    // that drove the decision, so a premature free can be caught and checked against the inc /
    // dec-on-free paths. World-stopped, so the fprintf ordering is clean.
    static int trace = -1;
    if (trace < 0) trace = (getenv("ALASKA_RECLAIM_TRACE") != nullptr) ? 1 : 0;

    size_t candidates = 0;
    ck::vec<void *> to_free;

    // Cycle members the collector proved garbage. Trial deletion already removed their
    // out-edges, so they are freed without dec-on-free -- and only all together: keeping
    // one (held from a global, or pinned by liballocs) while freeing its peers would leave
    // it naming freed handles. If any is still held, put the edges back instead.
    auto &cc = alaska::Runtime::get().cycle_collector;
    bool keep = false;
    for (auto *m : cc.proven) {
      if (!alaska::Runtime::get().handle_table.is_live_handle(m) || m->get_refcount() != 0 ||
          alaska::gc::present_test(m) || held_by_policy(m)) {
        keep = true;
        break;
      }
    }
    size_t proven_freed = 0;
    if (keep) {
      cc.restore_proven(tc);
    } else {
      for (auto *m : cc.proven) {
        if (unlikely(trace))
          fprintf(stderr, "[reclaim] FREE cycle member handle=%p mapping=%p backing=%p\n",
              m->to_handle(), (void *)m, m->get_pointer());
        tc.hfree(m->to_handle());
        proven_freed++;
      }
      cc.proven.clear_with_capacity();
    }
    if (cycle_freed) *cycle_freed = proven_freed;

    ck::vec<alaska::Mapping *> cands;
    alaska::gc::nullcount_bm_collect(cands);
    for (auto *m : cands) {
      candidates++;
      // Skip mappings that are NOT live -- but is_free() (the invl bit) is UNRELIABLE for slabs:
      // SizedAllocator's free list (HandleSlab uses one) links freed slots via a Block.next at
      // offset 0 and never sets invl, so a mapping already on the handle free list reads
      // is_free()==false. is_live_handle catches it: a free-list link's "backing" points back INTO
      // the handle table, which it rejects. Without this, a mapping freed earlier this barrier
      // (e.g. flush_reuse_cache's put) but still in the nullcount set is re-freed here -> a DOUBLE
      // put that links a live-valued word onto the slab free list (the HandleSlab::alloc crash).
      if (!alaska::Runtime::get().handle_table.is_live_handle(m)) continue;
      if (m->get_refcount() != 0) continue;       // re-published (defensive)
      if (alaska::gc::present_test(m)) continue;   // on some thread's stack
      // Any other lifetime policy overrides the GC: a held handle is kept alive even
      // at refcount 0 and stack-unreachable. Its bit stays set and it is reconsidered
      // on later barriers, becoming reclaimable once the policy is detached.
      if (held_by_policy(m)) continue;
#if ALASKA_REFCOUNT_FREE_TYPED
      // Its children cannot be dropped before its type is known: a later barrier's.
      if (&alaska_typed_pending && alaska_typed_pending(m->get_pointer())) continue;
#endif
      if (unlikely(trace)) {
        fprintf(stderr,
            "[reclaim] FREE handle=%p mapping=%p backing=%p rc=%lu pinned=%d on_nullcount=%d\n",
            m->to_handle(), (void *)m, m->get_pointer(), (unsigned long)m->get_refcount(),
            (int)m->is_pinned(), (int)m->is_on_nullcount());
      }
      to_free.push(m->to_handle());
    }
    // Clear the reclaimed handles' bits AND the per-Mapping hint, keeping the two in
    // lockstep (see nullcount_update). Clearing the hint also means the hfree below
    // sees is_on_nullcount() == false and skips its own redundant nullcount_forget.
    for (auto *h : to_free) {
      auto *m = alaska::Mapping::from_handle_safe(h);
      if (m) {
        alaska::gc::nullcount_bm_clear(m);
        m->set_on_nullcount(false);
      }
    }

    for (auto *h : to_free) {
      ::alaska_hfree_dec_children(h);
      tc.hfree(h);
    }
    if (getenv("RECLAIM_DEBUG")) {
      fprintf(stderr, "[reclaim] candidates=%zu present_marks=%lu freed=%zu\n",
              candidates, alaska::gc::g_mark_count, (size_t)to_free.size() + proven_freed);
    }
#if ALASKA_ENABLE_EVENT_COUNTERS
    alaska::events::gc_free_event((uint64_t)(to_free.size() + proven_freed));
#endif
    return (size_t)to_free.size() + proven_freed;
  }

}  // namespace alaska
#endif  // ALASKA_ENABLE_CYCLE_COLLECTION
