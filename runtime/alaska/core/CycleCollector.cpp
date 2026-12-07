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

// Synchronous cycle collection for Anchorage.
//
// This is a faithful, iterative implementation of the "trial deletion"
// algorithm from Bacon & Rajan, "Concurrent Cycle Collection in Reference
// Counted Systems" (2001). The recursion in the paper is rewritten with
// explicit work-stacks so that collecting a deep structure cannot overflow the
// (anchorage) thread stack. The "expand each node exactly once" invariant that
// makes the recursive version correct is preserved by guarding expansion on the
// node's color.
//
// All graph mutation happens while the world is stopped (see
// `CycleCollector::collect`'s contract), so the per-object color/refcount state
// can be touched without atomics. The only thing that races with application
// threads is `register_candidate`/`forget`, which append to / drop from a
// per-handle-address shard guarded by that shard's own lock (so independent
// mutators do not serialize on a single global lock); collect() drains the shards
// with try_lock so it can never block on a mutator the barrier parked mid-append.

#include <assert.h>  // ck/func.h uses assert() but does not include it
#include <alaska/core/CycleCollector.hpp>
#include <alaska/core/Runtime.hpp>
#include <alaska/core/ThreadCache.hpp>
#include <alaska/handles/gc_bitmaps.hpp>
#include <alaska/util/NoStop.hpp>

// Does a liballocs lifetime policy other than alaska's hold the object at this
// base? Then it is a root, as a pinned handle is: the GC never lets go of it.
// An older liballocs (no release hook) is asked about its manual policy only.
// Weak: alaska runs without liballocs.
extern "C" int __liballocs_alaska_release(void *base, unsigned long how) __attribute__((weak));
extern "C" int __liballocs_alaska_held_by_others(void *base) __attribute__((weak));
extern "C" int __liballocs_alaska_manual_pinned(void *base) __attribute__((weak));

namespace alaska {

  using Color = CycleCollector::Color;

  static inline alaska::Mapping *pop_back(ck::vec<alaska::Mapping *> &v) {
    auto *x = v.last();
    v.remove(v.size() - 1);
    return x;
  }

  Color CycleCollector::color_of(alaska::Mapping *m) const {
    auto it = colors.find(m);
    if (it == colors.end()) return Color::Black;
    return (*it).value;
  }

  void CycleCollector::set_color(alaska::Mapping *m, Color c) {
    // Keep the map sparse: Black is the default, so it is never stored. This
    // also means a freed-and-recycled handle naturally reads back as Black.
    if (c == Color::Black) {
      colors.remove(m);
    } else {
      colors.set(m, c);
    }
  }

  bool CycleCollector::is_collectable(alaska::Mapping *m) {
    // is_live_handle, not valid_handle() + !is_free(): it also bounds-checks the slot
    // before reading it, and rejects a mapping whose backing lies inside the table or is
    // null. (A free-list slot has invl set: set_next sets it.) See
    // HandleTable::is_live_handle.
    return rt.handle_table.is_live_handle(m);
  }

  // A "child" is any word in the object that decodes to a live handle. This is
  // deliberately the same conservative scan the localizer uses (walk_structure):
  // a word that merely looks like a handle is treated as one. Sound only if every
  // handle-shaped word in a handle slot is a counted reference (slots are zeroed,
  // stores and copies go through the barriers): a white member's trial decrements
  // are never restored, so a false edge from garbage undercounts its target for good.
  void CycleCollector::visit_children(
      alaska::ThreadCache &tc, alaska::Mapping *m, ck::vec<alaska::Mapping *> &out) {
    if (m == nullptr || m->is_free()) return;
    void *handle = m->to_handle();
    size_t size = tc.get_size(handle);
    if (size < sizeof(void *)) return;

    void **words = (void **)m->get_pointer();
    if (words == nullptr) return;
    size_t n = size / sizeof(void *);
    for (size_t i = 0; i < n; i++) {
      auto *child = alaska::Mapping::from_handle_safe(words[i]);
      if (not is_collectable(child)) continue;
      out.push(child);
    }
  }

  // A handle proven to be part of a garbage cycle. We deliberately do NOT free it
  // here: an object's words are read by the traversal until collect() is done.
  // The barrier frees the members right after, in the same stop-the-world (see
  // rt/refcount.cpp). Trial deletion has driven each member's count to 0 and
  // taken out every edge it holds, so that free must not run dec-on-free on it.
  //
  // dev-rc: main-rc handed them to the zero-refcount set and let the stackscan
  // reclaim free them, with dec-on-free like any zero-refcount handle: a second
  // decrement of every child (a live one could reach 0, in-cycle counts wrapped
  // to 16383), and a member held only by a stack word was kept while its peers
  // were freed. Present handles are roots now (is_root) and members go on their
  // own list.
  void CycleCollector::reclaim(alaska::ThreadCache &tc, alaska::Mapping *m) {
    (void)tc;
    if (m == nullptr || m->is_free()) return;
    garbage.push(m);
  }

  void CycleCollector::take_garbage(ck::vec<alaska::Mapping *> &out) {
    for (auto *m : garbage)
      out.push(m);
    garbage.clear_with_capacity();
  }

  bool CycleCollector::is_root(alaska::Mapping *s) const {
    if (s->is_pinned()) return true;
    if (&__liballocs_alaska_release) {
      if (&__liballocs_alaska_held_by_others && __liballocs_alaska_held_by_others(s->get_pointer()))
        return true;
    } else if (&__liballocs_alaska_manual_pinned &&
               __liballocs_alaska_manual_pinned(s->get_pointer())) {
      return true;
    }
    return use_present && alaska::gc::present_test(s);
  }

  // Map a handle to its candidate shard. The low bits of a Mapping pointer are
  // alignment zeros, so shift them off before masking to spread handles evenly.
  CycleCollector::CandidateShard &CycleCollector::shard_for(alaska::Mapping *m) {
    uintptr_t x = reinterpret_cast<uintptr_t>(m) >> 4;
    return candidate_shards[x & (kCandidateShards - 1)];
  }

  // PossibleRoot(S). Hot path: append to this handle's shard only. No global lock,
  // and no `colors` write -- buffer membership *is* the "purple" marker now, and the
  // transient coloring is established later, in collect(), under no contention.
  void CycleCollector::register_candidate(alaska::Mapping *m) {
    if (m == nullptr) return;
    auto &sh = shard_for(m);
    // The barrier's frees and decrements take shard locks too (see NoStop.hpp).
    alaska::NoStopRegion ns;
    ns.acquire(sh.lock);
    if (!sh.buffered.contains(m)) {  // else already buffered (dedup within the shard)
      sh.buffered.add(m);
      sh.roots.push(m);
      __atomic_fetch_add(&total_buffered, 1, __ATOMIC_RELAXED);
    }
    sh.lock.unlock();
  }

  void CycleCollector::forget(alaska::Mapping *m) {
    if (m == nullptr) return;
    // Fast path: nothing is buffered anywhere, so there is nothing to forget. Keeps
    // the common hfree path off the shard locks entirely.
    if (__atomic_load_n(&total_buffered, __ATOMIC_RELAXED) == 0) return;
    auto &sh = shard_for(m);
    alaska::NoStopRegion ns;
    ns.acquire(sh.lock);
    if (sh.buffered.contains(m)) {
      sh.buffered.remove(m);
      // The (now stale) entry is left in sh.roots; the collect() drain skips any
      // root no longer present in sh.buffered, so it never gets traced.
      __atomic_fetch_sub(&total_buffered, 1, __ATOMIC_RELAXED);
    }
    sh.lock.unlock();
  }

  // MarkGray(S), iterative. Each node is expanded once (the first time it is
  // popped while not already gray); every out-edge of an expanded node performs
  // exactly one trial decrement, matching the recursive form.
  void CycleCollector::mark_gray(alaska::ThreadCache &tc, alaska::Mapping *root) {
    trace_stack.clear_with_capacity();
    trace_stack.push(root);
    while (not trace_stack.is_empty()) {
      auto *s = pop_back(trace_stack);
      if (color_of(s) == Color::Gray) continue;
      set_color(s, Color::Gray);
      trace_children.clear_with_capacity();
      visit_children(tc, s, trace_children);
      for (auto *t : trace_children) {
        t->dec_refcount();  // subtract this internal edge
        trace_stack.push(t);
      }
    }
  }

  // Scan(S), iterative.
  void CycleCollector::scan(alaska::ThreadCache &tc, alaska::Mapping *root) {
    trace_stack.clear_with_capacity();
    trace_stack.push(root);
    while (not trace_stack.is_empty()) {
      auto *s = pop_back(trace_stack);
      if (color_of(s) != Color::Gray) continue;
      // A node is live if it still has an external reference (refcount > 0 after
      // trial deletion) or if it is a root the count does not see -- pinned, or
      // marked present by the barrier's scan of stacks, registers and globals.
      // Those references are not counted in the refcount (deferred reference
      // counting, cf. Deutsch & Bobrow), so this is how we see them here.
      if (s->get_refcount() > 0 || is_root(s)) {
        // dev-rc: live only by a root the count does not see: nothing tells the
        // collector when that root goes, so it is watched (see recheck_roots).
        if (s->get_refcount() == 0) uncounted_roots.push(s);
        scan_black(tc, s);
      } else {
        set_color(s, Color::White);
        trace_children.clear_with_capacity();
        visit_children(tc, s, trace_children);
        for (auto *t : trace_children)
          trace_stack.push(t);
      }
    }
  }

  // ScanBlack(S), iterative. Restores the refcounts that mark_gray subtracted
  // for everything reachable from a live node.
  void CycleCollector::scan_black(alaska::ThreadCache &tc, alaska::Mapping *root) {
    // Own pair of scratch buffers: scan() calls this while its own trace_stack walk
    // is in flight, so reusing trace_stack here would corrupt the outer traversal.
    sb_stack.clear_with_capacity();
    sb_stack.push(root);
    while (not sb_stack.is_empty()) {
      auto *s = pop_back(sb_stack);
      if (color_of(s) == Color::Black) continue;
      set_color(s, Color::Black);
      sb_children.clear_with_capacity();
      visit_children(tc, s, sb_children);
      for (auto *t : sb_children) {
        t->inc_refcount();  // put back the edge mark_gray removed
        if (color_of(t) != Color::Black) sb_stack.push(t);
      }
    }
  }

  // CollectWhite(S), iterative. Rather than free in place (which would tear down
  // an object's data before we have finished reading its children), we colour
  // the whole white component black and append its members to `out`; the caller
  // frees them afterwards.
  void CycleCollector::collect_white(
      alaska::ThreadCache &tc, alaska::Mapping *root, ck::vec<alaska::Mapping *> &out) {
    trace_stack.clear_with_capacity();
    trace_stack.push(root);
    while (not trace_stack.is_empty()) {
      auto *s = pop_back(trace_stack);
      if (color_of(s) != Color::White) continue;
      if (buffered.contains(s)) continue;
      set_color(s, Color::Black);
      trace_children.clear_with_capacity();
      visit_children(tc, s, trace_children);
      for (auto *t : trace_children)
        trace_stack.push(t);
      out.push(s);
    }
  }

  void CycleCollector::recheck_roots(bool present_roots) {
    use_present = present_roots;
    ck::vec<alaska::Mapping *> gone;
    for (auto *s : watched_roots) {
      // Freed, recycled or at 0 (the reclaim's then), or still a root: done with it,
      // or not yet. A recycled slot made a candidate is only a wasted trace.
      if (!is_collectable(s) || s->get_refcount() == 0) {
        gone.push(s);
      } else if (!is_root(s)) {
        register_candidate(s);
        gone.push(s);
      }
    }
    for (auto *s : gone)
      watched_roots.remove(s);
  }

  size_t CycleCollector::collect(alaska::ThreadCache &tc, bool present_roots) {
    ck::vec<alaska::Mapping *> to_free;
    use_present = present_roots;
    uncounted_roots.clear_with_capacity();

    {
      // Drain the per-handle candidate shards into the working buffer. The world is
      // stopped, but a mutator could be parked mid-register_candidate holding a
      // shard lock, so try_lock and SKIP a contended shard (its candidates drain
      // next cycle) -- the same non-blocking discipline reclaim_dead_handles uses.
      // Blocking here would deadlock against the parked mutator.
      roots.clear_with_capacity();
      buffered.clear();
      for (auto &sh : candidate_shards) {
        if (!sh.lock.try_lock()) continue;  // dev-rc: ck::mutex try_lock is nonzero on success
        for (auto *m : sh.roots) {
          // Skip entries dropped by forget() (no longer in sh.buffered) and any
          // cross-shard duplicate (defensive; a handle maps to a single shard).
          if (sh.buffered.contains(m) && not buffered.contains(m)) {
            buffered.add(m);
            roots.push(m);
          }
        }
        size_t live = sh.buffered.size();
        sh.roots.clear_with_capacity();
        sh.buffered.clear();
        sh.lock.unlock();
        __atomic_fetch_sub(&total_buffered, live, __ATOMIC_RELAXED);
      }

      // MarkRoots: keep only the genuine candidates; everything else is no longer a
      // possible cycle root and is dropped from the working buffer. Candidacy is now
      // "was buffered (we are iterating drained roots) and is still a live handle
      // with refcount > 0"; the old purple-color test is subsumed by buffer
      // membership, which register_candidate no longer has to stamp on the hot path.
      ck::vec<alaska::Mapping *> work;
      for (auto *s : roots) {
        if (is_collectable(s) && s->get_refcount() > 0) {
          work.push(s);
        } else {
          buffered.remove(s);
        }
      }
      roots.clear_with_capacity();

      for (auto *s : work)
        mark_gray(tc, s);
      for (auto *s : work)
        scan(tc, s);
      for (auto *s : work) {
        buffered.remove(s);
        collect_white(tc, s, to_free);
      }
    }

    // A member's edges to objects outside the garbage stay taken out: those
    // objects lost a reference for good, as by a decrement barrier, so route them
    // as it would. One at 0 now (a stack holds it, say) goes on the zero-refcount
    // set, or nothing would ever free it; one still above 0 may root a cycle.
    for (auto *s : to_free)
      set_color(s, Color::White);
    for (auto *s : to_free) {
      trace_children.clear_with_capacity();
      visit_children(tc, s, trace_children);
      for (auto *t : trace_children) {
        if (color_of(t) == Color::White) continue;
        if (t->get_refcount() == 0) {
          alaska::gc::nullcount_bm_set(t);
          t->set_on_nullcount(true);
        } else {
          register_candidate(t);
        }
      }
    }
    for (auto *s : to_free)
      set_color(s, Color::Black);

    // A cycle that only a stack, register, global or pin kept alive this time is
    // garbage once that goes, with no count changing to make it a candidate again:
    // watch its root (recheck_roots). (One the members' edges left at 0 is on the
    // zero-refcount set instead.)
    for (auto *s : uncounted_roots)
      if (s->get_refcount() > 0) watched_roots.add(s);

    // Hand the proven members over. Nothing is freed here.
    size_t freed = 0;
    for (auto *s : to_free) {
      reclaim(tc, s);
      freed++;
    }
    num_collected += freed;
    return freed;
  }

}  // namespace alaska
