#include <ck/vec.h>
#include <alaska.h>
#include <alaska/alaska.hpp>
#include <alaska/core/Runtime.hpp>
#include <alaska/core/ThreadCache.hpp>
#include <alaska/handles/gc_bitmaps.hpp>
#include <alaska/core/EventCounters.hpp>
#include <rt/barrier.hpp>
#include <rt/refcount.hpp>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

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

// liballocs (weak: alaska runs without it). __liballocs_alaska_release: alaska
// lets go of an object; liballocs frees it (through alaska_liballocs_free) if no
// other lifetime policy holds it. An older liballocs has only the other two:
// __liballocs_alaska_manual_pinned, does its manual policy hold the object at
// this base (then the GC keeps it), and __liballocs_notify_alaska_free, which
// drops its record of a base the GC frees. All read the insert, with no lock.
extern "C" int __liballocs_alaska_release(void *base, unsigned long how) __attribute__((weak));
extern "C" int __liballocs_alaska_manual_pinned(void *base) __attribute__((weak));
extern "C" void __liballocs_notify_alaska_free(void *base) __attribute__((weak));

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

// The calling thread's thread cache.
static inline alaska::ThreadCache *get_tc_r(void) { return alaska::ThreadCache::current(); }

// The introspection calls report counts as the calling thread's own stores left
// them: with deferred increments, its log is applied first.
static inline void apply_own_increments(void) {
#if ALASKA_ENABLE_DEFER_RC
  get_tc_r()->drain_inc();
#endif
}

// The inc/dec barrier fast paths now live in core/translate.cpp (so they inline at
// each store site instead of being a cross-library call); declare them for the few
// in-library callers below (alaska_inc_handles_in_range / alaska_hfree_dec_children).
extern "C" void alaska_inc_refcount(void *ptr);
extern "C" void alaska_dec_refcount(void *ptr);


namespace alaska {

#if ALASKA_ENABLE_CYCLE_COLLECTION
  // The GC's diagnostic switches, read once at load rather than with the world
  // stopped (where nothing may print: a stopped thread may hold stdio's lock).
  //  ALASKA_NO_GC_FREE: skip both world-stopped freers, the cycle collector and
  //    the stackscan reclaim. If a crash vanishes with it, a GC freer is releasing
  //    a still-live node. Leaks reclaimable garbage, so it says so.
  //  ALASKA_RECLAIM_TRACE: print every node the reclaim frees, and why.
  //  ALASKA_RECLAIM_DEBUG: print each reclaim's totals.
  // The two prints run with the world stopped: a thread stopped inside stdio can
  // hang them.
  static bool no_gc_free_on, reclaim_trace_on, reclaim_debug_on;
  __attribute__((constructor)) static void gc_read_switches(void) {
    no_gc_free_on = getenv("ALASKA_NO_GC_FREE") != nullptr;
    reclaim_trace_on = getenv("ALASKA_RECLAIM_TRACE") != nullptr;
    reclaim_debug_on = getenv("ALASKA_RECLAIM_DEBUG") != nullptr;
    if (no_gc_free_on)
      fprintf(stderr,
          "alaska: ALASKA_NO_GC_FREE is set: zero-refcount handles and garbage cycles are "
          "never freed (a diagnostic); unset it to free them\n");
  }

  // Where the GC lets go of a handle it found dead: every free the barrier itself
  // decides goes through here, and only those (the program's own frees, and the
  // drain of its deferred ones, do not). `dec_children`: a plain zero-refcount
  // handle still owes its children their decrements; a cycle member does not, as
  // trial deletion took out every edge it holds. With the world stopped, so it
  // frees through `tc`, the orchestrator's own cache, never the public hfree:
  // with_barrier holds every thread cache's lock, which the deferred path takes.
  //
  // Under liballocs alaska's hold is one lifetime policy among the others: the
  // GC releases it, only if it is the last one, and liballocs then forgets the
  // object and hands it back for the free (gc_free_released, in the same call).
  // Returns false if another policy holds it: it stays on the zero-refcount set
  // and is asked about again at the next barrier. An older liballocs is asked
  // only about its manual policy, and told of the free after the barrier.
  static alaska::ThreadCache *let_go_tc;

  static bool gc_let_go(alaska::ThreadCache &tc, alaska::Mapping *m, bool dec_children) {
    void *h = m->to_handle();
    if (&__liballocs_alaska_release) {
      let_go_tc = &tc;
      int r = __liballocs_alaska_release(m->get_pointer(),
          ALASKA_REL_IF_LAST | ALASKA_REL_BARRIER | (dec_children ? 0 : ALASKA_REL_NO_DEC));
      let_go_tc = nullptr;
      if (r >= 0) return r == 1;
      // Not liballocs' to say: it has forgotten the object, taking no lock as
      // ALASKA_REL_BARRIER asks, so it is freed as without it. Not told of the free:
      // that notice takes liballocs' locks, which a stopped thread may hold.
    } else if (&__liballocs_notify_alaska_free) {
      if (&__liballocs_alaska_manual_pinned && __liballocs_alaska_manual_pinned(m->get_pointer()))
        return false;
      // The notice takes liballocs' locks, which a stopped thread may hold: given
      // once the world runs again, and the handle freed then (gc_after_barrier).
      // Till then it is live, so the notice still leads to its record; off the GC's
      // sets, so no pass or barrier lets go of it again; pinned, so not moved.
      if (dec_children) ::alaska_hfree_dec_children(h);
      alaska::Runtime::get().cycle_collector.forget(m);
      nullcount_update(h, false);
      m->set_pinned(true);
      tc.notify_after_barrier.push(m);
      return true;
    }
    if (dec_children) ::alaska_hfree_dec_children(h);
    tc.hfree(h, /*allow_reuse=*/false);
    return true;
  }

  bool gc_free_released(void *h, bool dec_children) {
    if (let_go_tc == nullptr) return false;
    if (dec_children) ::alaska_hfree_dec_children(h);
    let_go_tc->hfree(h, /*allow_reuse=*/false);
    return true;
  }

  // One pass of the stackscan reclaim: let go of every zero-refcount handle that
  // the barrier's conservative scan did NOT mark present -- not on any thread's
  // stack, in its registers or in the program's globals -- and that is not pinned.
  // With the world stopped the present set is a perfect snapshot. Its children are
  // dropped first (dec-on-free): a plain zero-refcount handle still owes them that,
  // unlike a cycle member (see gc_in_barrier). A child that drops to 0 lands on the
  // set for the next pass. A handle another lifetime policy holds stays on the set.
  //
  // The zero-refcount set is the lock-free bitmap (alaska::gc::nullcount_bm_*),
  // mutated only by atomic OR/AND. A mutator the barrier stopped mid-update
  // therefore cannot leave it torn, so this needs no lock.
  static size_t reclaim_pass(alaska::ThreadCache &tc) {
    auto &ht = alaska::Runtime::get().handle_table;

    ck::vec<alaska::Mapping *> cands;
    ck::vec<alaska::Mapping *> to_free;
    alaska::gc::nullcount_bm_collect(cands);
    for (auto *m : cands) {
      // Not live: freed since its bit was set (a stale bit; hfree normally takes
      // it), or a slot drained outside a barrier and not yet on its free list.
      if (!ht.is_live_handle(m)) {
        alaska::gc::nullcount_bm_clear(m);
        continue;
      }
      // Counted again: resurrected (the inc's slow path clears the bit once the
      // thread runs again), or a count a hand-freeing program wrapped.
      if (m->get_refcount() != 0) continue;
      if (alaska::gc::present_test(m)) continue;  // on some stack, register or global
      // A pinned handle is kept even at refcount 0; it is reconsidered on later
      // barriers, reclaimable once unpinned.
      if (m->is_pinned()) continue;
      to_free.push(m);
    }
    // All decided before any is freed: a free drops its children's counts, and
    // the snapshot above is this pass's. hfree clears a freed handle's bit and
    // hint; a kept one keeps both.
    size_t freed = 0;
    for (auto *m : to_free) {
      if (unlikely(reclaim_trace_on)) {
        fprintf(stderr, "[reclaim] FREE handle=%p mapping=%p backing=%p\n", m->to_handle(),
            (void *)m, m->get_pointer());
      }
      if (gc_let_go(tc, m, /*dec_children=*/true)) freed++;
    }
    return freed;
  }

  // A chain of zero-refcount objects frees one level per pass; bound the pause.
  static constexpr int kReclaimPasses = 16;

  size_t reclaim_dead_handles(alaska::ThreadCache &tc) {
    size_t freed = 0, n;
    int passes = 0;
    do {
      n = reclaim_pass(tc);
      freed += n;
    } while (n > 0 && ++passes < kReclaimPasses);
    if (reclaim_debug_on) {
      fprintf(stderr, "[reclaim] freed=%zu passes=%d present_marks=%lu\n", freed, passes,
          alaska::gc::g_mark_count);
    }
    return freed;
  }
#endif

  void gc_after_barrier(alaska::ThreadCache &tc) {
#if ALASKA_ENABLE_CYCLE_COLLECTION
    for (auto *m : tc.notify_after_barrier) {
      __liballocs_notify_alaska_free(m->get_pointer());
      tc.hfree(m->to_handle(), /*allow_reuse=*/false);
    }
    tc.notify_after_barrier.clear_with_capacity();
#else
    (void)tc;
#endif
  }

  // What every stop-the-world does for the refcount runtime, in this order, on the
  // orchestrator inside with_barrier (the world stopped, every thread cache's lock
  // held, the present marks of this barrier complete: barrier.cpp computes them
  // before the callback runs). `tc` is the orchestrator's own cache. Returns the
  // number of handles the GC freed; with `collect`, the number the cycle collector
  // proved garbage goes to `*proven`.
  size_t gc_in_barrier(alaska::ThreadCache &tc, bool collect, size_t *proven) {
    auto &rt = alaska::Runtime::get();
#if ALASKA_ENABLE_DEFER_RC
    // Every thread's logged increments, FIRST: a free or GC decision below must
    // not read a count an increment is still owed to.
    for (auto *tcx : rt.tcs)
      tcx->drain_inc_locked();
#endif

    // Every thread's deferred frees, before anything is traced or reclaimed: a
    // queued handle still reads live, so the collector could trace it as a member
    // and its recorded decrements would then land on counts trial deletion took.
    // rt.tcs is stable: with_barrier holds tcs_lock.
    for (auto *tcx : rt.tcs)
      tcx->drain_deferred_locked(tc);
    for (auto *m : rt.orphan_slots)
      tc.free_slot(m);
    rt.orphan_slots.clear_with_capacity();
#if ALASKA_ENABLE_REUSE_CACHE
    // Every thread's reuse cache, before any heap walk: a kept handle reads live
    // to the walks and to the reclaim, though the program freed it.
    for (auto *tcx : rt.tcs)
      tcx->flush_reuse_cache(tc);
#endif

    size_t freed = 0;
#if ALASKA_ENABLE_CYCLE_COLLECTION
    if (no_gc_free_on) return 0;
    // Marks missing a thread's stack would free what it holds (the scan said so).
    if (!alaska::barrier::present_scan_complete()) return 0;
    // A cycle root that a stack, register, global or pin alone kept is a candidate
    // again once this barrier's marks no longer find it.
    rt.cycle_collector.recheck_roots(/*present_roots=*/true);
    if (collect && rt.cycle_collector.candidate_count() > 0) {
      // The present marks root what stacks, registers and globals hold.
      size_t n = rt.cycle_collector.collect(tc, /*present_roots=*/true);
      if (proven) *proven = n;
      // Free the members now, in this stop-the-world, WITHOUT dec-on-free: trial
      // deletion already took out every edge they hold (their counts are 0, and
      // the edges to the rest went through the decrement routing in collect).
      ck::vec<alaska::Mapping *> garbage;
      rt.cycle_collector.take_garbage(garbage);
      // None is held by another lifetime policy (is_root), so each is let go:
      // kept, its edges would stay taken out by trial deletion.
      for (auto *m : garbage) {
        if (!rt.handle_table.is_live_handle(m)) continue;
        bool let_go = gc_let_go(tc, m, /*dec_children=*/false);
        ALASKA_ASSERT(let_go, "a proven cycle member was kept");
        if (let_go) freed++;
      }
    }
    // Then the zero-refcount handles, among them what the members' edges left at 0.
    freed += reclaim_dead_handles(tc);
#if ALASKA_ENABLE_EVENT_COUNTERS
    alaska::events::gc_free_event((uint64_t)freed);
#endif
#else
    (void)collect, (void)proven;
#endif
    return freed;
  }

}  // namespace alaska


// One stop-the-world GC step from a C entry point `who`. A declined barrier runs
// nothing; say so, as the caller would otherwise take 0 for "nothing to free".
static size_t run_gc(const char *who, bool collect, size_t *proven) {
  auto &rt = alaska::Runtime::get();
  // Make sure this thread has a thread cache *before* entering the barrier:
  // creating one needs locks the barrier already holds.
  auto *tc = get_tc_r();
  bool ran = false;
  size_t freed = 0;
#if ALASKA_ENABLE_CYCLE_COLLECTION
  alaska::barrier::present_scan_arm(true);  // only the GC reads the marks
#endif
  rt.with_barrier(
      [&]() {
        ran = true;
        freed = alaska::gc_in_barrier(*tc, collect, proven);
      },
      [&]() { alaska::gc_after_barrier(*tc); });
#if ALASKA_ENABLE_CYCLE_COLLECTION
  alaska::barrier::present_scan_arm(false);
#endif
  if (!ran) {
    fprintf(stderr,
        "alaska: %s did nothing: the runtime declined the barrier (a thread did not stop); "
        "call it again later\n",
        who);
  }
  return freed;
}

extern "C" {

/*
  HACK: this is not the most sophisticated way to prevent recursion, but it works for now... 
  
  For some reason, the refcount operations themselves can trigger refcount operations (e.g. if we need to read/write a handle's metadata).
  This shouldn't really happen as alaska functions are supposed to be escaped
*/
static thread_local bool in_refcount_operation = false;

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
  static int warned = 0;
  if (!__atomic_exchange_n(&warned, 1, __ATOMIC_RELAXED))
    fprintf(stderr,
        "alaska: a thread's deferred-increment log is full (or could not be mapped): its "
        "increments are eager until the next barrier drains it; raise ALASKA_INC_LOG_CAP\n");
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
#endif
}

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
// It uses is_live_handle, NOT valid_handle() + !is_free(): that also rejects a never-used
// slot and a mapping whose backing lies inside the table, as a free one (invl set by
// set_next). See HandleTable::is_live_handle. (Mirrors CycleCollector::is_collectable.)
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

  // Resolve the object's backing base. A handle's is its mapping's backing pointer.
  // dev-rc: a raw object (huge, or aligned above 8) is never a handle, so it is not
  // counted itself, but the inc barrier fires on handle stores into it too: scan it
  // as well, or its children's refcounts would never reach 0.
  auto &rt = alaska::Runtime::get();
  auto *m = alaska::Mapping::from_handle_safe(ptr);
  void **words;
  if (m != nullptr) {
    if (!rt.handle_table.is_live_handle(m)) return;
    words = (void **)m->get_pointer();
  } else {
    if (!rt.huge_allocator.owns(ptr)) return;  // not ours (e.g. glibc's)
    words = (void **)ptr;
  }

  size_t size = alaska::halloc_usable_size(ptr);  // the whole slot, zeroed at halloc
  if (size < sizeof(void *)) return;

  // Only decrement words that are validated live handles -- a raw word that merely
  // has the handle bit set is NOT safe to hand to dec_refcount (see above).
  size_t n = size / sizeof(void *);
  for (size_t i = 0; i < n; i++) {
    if (words[i] != nullptr && word_is_live_handle(words[i])) alaska_dec_refcount(words[i]);
  }
  // `words` is ptr's raw backing. The barrier drain runs this with the world
  // stopped, but alaska_hfree_now and a backpressure drain run it on a mutator, no
  // lock the barrier waits for held: keep ptr where the barrier's scan holds it,
  // so compaction does not move the object under the scan. (main-rc 7a8384ea)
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
  // The compiler calls this at a byte copy, on a mutator with no lock held: a
  // barrier can stop it mid-scan. The scan's cursor, a raw pointer into the
  // destination, is in a register or on the stack all along, and the barrier
  // holds the heap page it points into (or the one before, at the end), so
  // compaction does not move the object under it. dev-rc: main-rc (7a8384ea)
  // found and kept the destination's handle instead, a lookup per byte copy.
  // Only increment validated live handles. This scans arbitrary copied bytes, so
  // a raw word with the handle bit set is NOT safe to hand to inc_refcount without
  // the bounds check in word_is_live_handle (see there).
  size_t n = bytes / sizeof(void *);
  for (size_t i = 0; i < n; i++) {
    if (words[i] != nullptr && word_is_live_handle(words[i])) alaska_inc_refcount(words[i]);
  }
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
  
  // Only a live handle has a count: not a garbage word with bit 63 set.
  if (!alaska::Mapping::could_be_aligned_handle(ptr)) return 0;
  auto mapping = alaska::Mapping::from_handle(ptr);
  if (!alaska::Runtime::get().handle_table.is_live_handle(mapping)) return 0;
  
  apply_own_increments();
  // Get and return the refcount using the mapping's method
  return (unsigned long)mapping->get_refcount();
}

int alaska_nullcount_map_size(){
  apply_own_increments();
  return (int)alaska::gc::nullcount_bm_count();
}

void alaska_nullcount_map_foreach(void (*fn)(void* ptr)) {
  apply_own_increments();
  ck::vec<alaska::Mapping *> cands;
  alaska::gc::nullcount_bm_collect(cands);
  for (auto *m : cands) fn(m->to_handle());
}

// Copy the current set of zero-refcount handles into `out` (capacity `cap`).
// Returns the *total* number of entries; if that exceeds `cap` the caller should
// grow `out` and call again.
size_t alaska_nullcount_snapshot(void **out, size_t cap) {
  apply_own_increments();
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

// Record a handle as zero-refcount (bit and hint), as a decrement to 0 does: the
// next reclaim frees it unless a stack, register or global holds it or it is
// pinned. (The cycle collector keeps its own list of proven members.)
void alaska_nullcount_add(void *ptr) {
  nullcount_update(ptr, /*add=*/true);
}

int alaska_is_handle(void *ptr) { return alaska::Mapping::is_handle(ptr); }

// Is ptr a live (allocated, not freed) handle?
int alaska_is_live_handle(void *ptr) {
  if (not alaska::Mapping::could_be_aligned_handle(ptr)) return 0;
  return alaska::Runtime::get().handle_table.is_live_handle(alaska::Mapping::from_handle(ptr));
}

#if ALASKA_ENABLE_CYCLE_COLLECTION
/**
 * alaska_collect_cycles - Run one cycle collection.
 *
 * Stops the world (Runtime::with_barrier) and, in that one stop-the-world: drains
 * every thread's deferred frees, runs synchronous trial-deletion cycle collection
 * over the buffered candidate roots (a handle the barrier's scan found is a root),
 * frees the handles only cycles kept alive, then reclaims the zero-refcount
 * handles no stack, register or global holds. Returns the number of handles proven
 * garbage (and freed). If the runtime declines the barrier, nothing runs and it
 * says so on stderr.
 */
unsigned long alaska_collect_cycles(void) {
  size_t proven = 0;
  run_gc("alaska_collect_cycles", /*collect=*/true, &proven);
  return proven;
}

// Number of candidate cycle roots currently buffered.
unsigned long alaska_cycle_candidate_count(void) {
  return alaska::Runtime::get().cycle_collector.candidate_count();
}

// Total number of handles reclaimed by the cycle collector so far.
unsigned long alaska_cycles_collected(void) {
  return alaska::Runtime::get().cycle_collector.total_collected();
}
#else
// No cycle collector in this build.
unsigned long alaska_collect_cycles(void) { return 0; }
unsigned long alaska_cycle_candidate_count(void) { return 0; }
unsigned long alaska_cycles_collected(void) { return 0; }
#endif  // ALASKA_ENABLE_CYCLE_COLLECTION

/**
 * alaska_refcount_reclaim - Reclaim zero-refcount handles now.
 *
 * One stop-the-world as the barrier thread runs it, without the cycle collection:
 * every thread's deferred frees drained, then every zero-refcount handle that no
 * stack, register or global holds freed (its children dropped). Returns the number
 * of handles freed; 0 in a build without ALASKA_ENABLE_CYCLE_COLLECTION, where the
 * zero-refcount set is not kept and only the drain runs.
 */
unsigned long alaska_refcount_reclaim(void) {
  return run_gc("alaska_refcount_reclaim", /*collect=*/false, nullptr);
}
}  // extern "C"

