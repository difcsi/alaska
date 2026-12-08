#include <ck/vec.h>
#include <alaska/alaska.hpp>
#include <alaska/Runtime.hpp>
#include <alaska/ThreadCache.hpp>
#include <alaska/gc_bitmaps.hpp>
#include <alaska/EventCounters.hpp>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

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

// The inc/dec barrier fast paths now live in core/translate.cpp (so they inline at
// each store site instead of being a cross-library call); declare them for the few
// in-library callers below (alaska_inc_handles_in_range / alaska_hfree_dec_children).
extern "C" void alaska_inc_refcount(void *ptr);
extern "C" void alaska_dec_refcount(void *ptr);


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
  if (new_count == 0) {
    // Record as a zero-refcount handle for the stackscan reclaim to consider.
    nullcount_update(ptr, /*add=*/true);
  } else {
    // The refcount dropped but is still non-zero -- the only situation in which the
    // handle can become the root of a garbage *cycle*, so hand it to the cycle
    // collector as a candidate root (Bacon & Rajan "purple").
    auto *m = alaska::Mapping::from_handle_safe(ptr);
    if (m) alaska::Runtime::get().cycle_collector.register_candidate(m);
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

void alaska_hfree_dec_children(void *ptr) {
  // DEFAULT ON (opt out with ALASKA_NO_FREE_DEC=1): dropping an aggregate's outgoing
  // handle references on free is required for refcounts to actually reach 0 and be
  // reclaimed (a stored-once handle is otherwise inc'd but never dec'd). It is paired
  // with copy-inc (alaska_inc_handles_in_range, also default on) so memcpy'd references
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

  // Only decrement words that are validated live handles -- a raw word that merely
  // has the handle bit set is NOT safe to hand to dec_refcount (see above).
  size_t n = size / sizeof(void *);
  for (size_t i = 0; i < n; i++) {
    if (words[i] != nullptr && word_is_live_handle(words[i])) alaska_dec_refcount(words[i]);
  }
  // `words` is ptr's raw backing, held live across this whole scan. The deferred drain and the
  // in-barrier reclaim run world-stopped and defer_free's bypasses hold the tc lock, so no barrier
  // lands; the inline free (ALASKA_NO_FREE_DEC_DEFER=1) holds no lock, and there keeping ptr's
  // handle live is what stops compaction moving the object out from under `words`.
  ALASKA_KEEP_HANDLE_ALIVE(ptr);
}

/**
 * alaska_inc_handles_in_range - Inc the handles a byte copy deposited.
 *
 * The store barrier (RefcountInc) only increments on pointer-*typed* stores, so a
 * memcpy/memmove of handle-containing memory creates new heap references to those
 * handles WITHOUT incrementing them. They would then be decremented on free
 * (alaska_hfree_dec_children) with no matching inc -- an underflow that could free
 * a live object. The compiler instruments every byte copy with a call to this
 * function over the destination range, keeping inc/dec balanced.
 *
 * Conservative word scan, exactly mirroring alaska_hfree_dec_children: a word that
 * decodes to a live handle is inc'd (alaska_inc_refcount ignores everything else).
 * `base` is the raw destination pointer, `bytes` the copy length.
 */
void alaska_inc_handles_in_range(void *base, size_t bytes) {
  // DEFAULT ON (opt out with ALASKA_NO_COPY_INC=1): inc-side partner of dec-on-free
  // (alaska_hfree_dec_children). A byte copy of handle-containing memory creates new heap
  // references without firing the store barrier; this re-balances them so the matching
  // dec-on-free does not underflow and free a live object. Kept in lockstep with
  // dec-on-free's default so the two stay balanced.
  static int enabled = -1;
  if (enabled < 0) enabled = (getenv("ALASKA_NO_COPY_INC") != nullptr) ? 0 : 1;
  if (!enabled) return;
  if (base == nullptr || bytes < sizeof(void *)) return;
  if (in_refcount_operation) return;
  void **words = (void **)base;
  // This is the one heap scan that runs on a mutator with NO tc lock held (the compiler calls it
  // inline at a byte copy), so a stop-the-world barrier CAN fire mid-scan. `base` is a raw backing
  // pointer with no handle in hand, so recover the destination object's handle once -- a single
  // page-table read, not per-word (walk() only allocates on a miss, and a live backing's entry is
  // always present) -- and keep it live across the scan so compaction cannot relocate the copy
  // destination and leave `words` dangling. See ALASKA_KEEP_HANDLE_ALIVE.
  void *dest_handle = nullptr;
  if (auto *hp = alaska::Runtime::get().heap.pt.get_unaligned(base)) {
    if (auto *dm = hp->mapping_of(base)) dest_handle = dm->to_handle();
  }
  // Only increment validated live handles. This scans arbitrary copied bytes, so
  // a raw word with the handle bit set is NOT safe to hand to inc_refcount without
  // the bounds check in word_is_live_handle (see there).
  size_t n = bytes / sizeof(void *);
  for (size_t i = 0; i < n; i++) {
    if (words[i] != nullptr && word_is_live_handle(words[i])) alaska_inc_refcount(words[i]);
  }
  if (dest_handle) ALASKA_KEEP_HANDLE_ALIVE(dest_handle);
}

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
 * Stops the world (via Anchorage's barrier) and runs synchronous trial-deletion
 * cycle collection over the buffered candidate roots, reclaiming any handles
 * that are only kept alive by reference cycles. Returns the number of handles
 * reclaimed. Note the barrier has a minimum interval, so back-to-back calls may
 * return 0 simply because no barrier was taken.
 */
unsigned long alaska_collect_cycles(void) {
  auto &rt = alaska::Runtime::get();
  // Make sure this thread has a thread cache *before* entering the barrier:
  // creating one needs locks the barrier already holds.
  auto *tc = get_tc_r();
  unsigned long reclaimed = 0;
  rt.with_barrier([&]() {
    rt.cycle_collector.recheck_roots();
    reclaimed = rt.cycle_collector.collect(*tc);
  });
  return reclaimed;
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


// liballocs lifetime-policy bridges (weak: Alaska runs standalone without them).
// __liballocs_alaska_manual_pinned reports whether the manual lifetime policy is
// attached to a backing object -- if so the GC must NOT reclaim it (the manual
// pin overrides the GC). __liballocs_notify_alaska_free drops liballocs' side-table
// type/site record for a base; reclaim calls it because it frees via tc.hfree,
// bypassing the public hfree that would otherwise notify. See
// contrib/liballocs/src/allocators/alaska.c.
extern "C" int  __liballocs_alaska_manual_pinned(void *base) __attribute__((weak));
extern "C" void __liballocs_notify_alaska_free(void *base)   __attribute__((weak));
// Set around the reclaim's hfree calls (rt/halloc.cpp, see alaska_hfree_now).
extern thread_local bool alaska_hfree_in_barrier;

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
  size_t reclaim_dead_handles(alaska::ThreadCache &tc) {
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
          alaska::gc::present_test(m) ||
          (&__liballocs_alaska_manual_pinned && __liballocs_alaska_manual_pinned(m->get_pointer()))) {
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
        if (&__liballocs_notify_alaska_free) __liballocs_notify_alaska_free(m->get_pointer());
        tc.hfree(m->to_handle());
        proven_freed++;
      }
      cc.proven.clear_with_capacity();
    }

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
      // Manual lifetime policy overrides the GC: a pinned handle is kept alive even
      // at refcount 0 and stack-unreachable. Its bit stays set and it is reconsidered
      // on later barriers, becoming reclaimable once unpinned (hfree).
      if (&__liballocs_alaska_manual_pinned &&
          __liballocs_alaska_manual_pinned(m->get_pointer())) continue;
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
      if (&__liballocs_notify_alaska_free) {
        auto *m = alaska::Mapping::from_handle_safe(h);
        if (m) __liballocs_notify_alaska_free(m->get_pointer());
        // liballocs with lifetime policies interposes hfree; ours (or a call liballocs
        // makes back into alaska_hfree_now) frees on the raw tc, as the barrier holds its lock.
        alaska_hfree_in_barrier = true;
        hfree(h); // we might hijack this from liballocs
        alaska_hfree_in_barrier = false;
      } else {
        // hfree(h);
        ::alaska_hfree_dec_children(h);
        tc.hfree(h); // optimisation in case liballocs is
      }
      
      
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
