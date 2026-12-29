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
#include <alaska/CycleCollector.hpp>
#include <alaska/NoStop.h>
#include <alaska/Runtime.hpp>
#include <alaska/ThreadCache.hpp>

// The stackscan's present bitmap (rt/gc_bitmaps.cpp). Weak because this
// translation unit links into alaska_core_static, which the unit tests build
// without the rt sources; there a null bridge just means no present roots.
extern "C" int alaska_gc_present_test(void *handle) __attribute__((weak));

namespace alaska {

  using Color = CycleCollector::Color;

  // Index of m's slot, else of the first reusable slot on its probe path.
  size_t CandidateSet::probe(alaska::Mapping *m) const {
    size_t mask = cap - 1;
    size_t i = (size_t)((((uintptr_t)m >> 3) * 0x9E3779B97F4A7C15ULL) >> 32) & mask;
    size_t reuse = cap;
    while (true) {
      auto s = slots[i];
      if (entry(s) == m) return i;
      if (s == 0) return reuse != cap ? reuse : i;
      if (s == kTombstone && reuse == cap) reuse = i;
      i = (i + 1) & mask;
    }
  }

  // Rehash the live entries into a table at most half full (dropping tombstones).
  void CandidateSet::grow(void) {
    size_t n = 16;
    while (n < (live + 1) * 2) n *= 2;
    auto *old = slots;
    size_t old_cap = cap;
    slots = (uintptr_t *)alaska_internal_calloc(n, sizeof(uintptr_t));
    cap = n;
    used = live;
    for (size_t j = 0; j < old_cap; j++)
      if (is_entry(old[j])) slots[probe(entry(old[j]))] = old[j];
    if (old) alaska_internal_free(old);
  }

  bool CandidateSet::add(alaska::Mapping *m, unsigned tag) {
    if ((used + 1) * 4 > cap * 3) grow();
    size_t i = probe(m);
    if (is_entry(slots[i])) return false;
    if (slots[i] == 0) used++;
    slots[i] = (uintptr_t)m | tag;
    live++;
    return true;
  }

  void CandidateSet::set(alaska::Mapping *m, unsigned tag) {
    if (not add(m, tag)) slots[probe(m)] = (uintptr_t)m | tag;
  }

  unsigned CandidateSet::tag(alaska::Mapping *m) const {
    if (live == 0) return 0;
    auto s = slots[probe(m)];
    return entry(s) == m ? s & 7 : 0;
  }

  bool CandidateSet::contains(alaska::Mapping *m) const { return live != 0 && entry(slots[probe(m)]) == m; }

  bool CandidateSet::remove(alaska::Mapping *m) {
    if (live == 0) return false;
    size_t i = probe(m);
    if (entry(slots[i]) != m) return false;
    slots[i] = kTombstone;
    live--;
    return true;
  }

  void CandidateSet::clear(void) {
    if (slots) alaska_internal_free(slots);
    slots = nullptr;
    cap = used = live = 0;
  }

  static inline alaska::Mapping *pop_back(ck::vec<alaska::Mapping *> &v) {
    auto *x = v.last();
    v.remove(v.size() - 1);
    return x;
  }

  Color CycleCollector::color_of(alaska::Mapping *m) const {
    return (Color)colors.tag(m);
  }

  void CycleCollector::set_color(alaska::Mapping *m, Color c) {
    // Keep the map sparse: Black is the default, so it is never stored. This
    // also means a freed-and-recycled handle naturally reads back as Black.
    if (c == Color::Black) {
      colors.remove(m);
    } else {
      colors.set(m, (unsigned)c);
    }
  }

  bool CycleCollector::is_collectable(alaska::Mapping *m) {
    // is_live_handle, not valid_handle() + !is_free(): a slot on the handle allocator's free
    // list keeps its invl bit clear (its word is a raw next-link), so is_free() reports it
    // live -- and trial deletion's inc/dec_refcount would then CAS-corrupt that link. See
    // HandleTable::is_live_handle.
    return rt.handle_table.is_live_handle(m);
  }

  // A "child" is any word in the object that decodes to a live handle. This is
  // deliberately the same conservative scan the localizer uses (walk_structure):
  // a word that merely looks like a handle is treated as one. Because the
  // algorithm only ever *trial* decrements and then restores live nodes, a false
  // edge can at worst keep real garbage alive -- it can never free a live
  // object whose refcount is accurate.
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
  // here: the cycle collector only *breaks* cycles. Trial deletion has driven this
  // handle's refcount to 0 and removed its out-edges for good, so it is NOT put on
  // the zero-refcount set (whose reclaim would drop those edges a second time with
  // dec-on-free). It goes on `proven`, which the in-barrier stackscan reclaim
  // (reclaim_dead_handles) frees as a whole -- or, if any member turns out to be
  // still held, hands back to restore_proven. Both phases run in the same barrier,
  // so a genuinely dead member is reclaimed this same cycle.
  void CycleCollector::reclaim(alaska::ThreadCache &tc, alaska::Mapping *m) {
    (void)tc;
    if (m == nullptr || m->is_free()) return;
    proven.push(m);
  }

  // Undo mark_gray for every proven member: put back each of its out-edges. A white
  // node was expanded exactly once and never blackened, so this restores the counts
  // to what they were before the collection. What held the cycle may go with no
  // count changing, so its members are watched (see recheck_roots).
  void CycleCollector::restore_proven(alaska::ThreadCache &tc) {
    for (auto *m : proven) {
      if (not is_collectable(m)) continue;
      trace_children.clear_with_capacity();
      visit_children(tc, m, trace_children);
      for (auto *t : trace_children)
        t->inc_refcount();
    }
    for (auto *m : proven)
      if (is_collectable(m) && m->get_refcount() > 0) watched_roots.add(m);
    proven.clear_with_capacity();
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
    // collect() takes shard locks too, and allocates (see NoStop.h).
    alaska::NoStopRegion ns;
    ck::scoped_lock l(sh.lock);
    if (not sh.buffered.add(m)) return;  // already buffered (dedup within the shard)
    sh.roots.push(m);
    __atomic_fetch_add(&total_buffered, 1, __ATOMIC_RELAXED);
  }

  // register_candidate from inside a barrier: a mutator parked mid-register_candidate
  // may hold the shard's lock, so never wait for it (as collect() does not). False if
  // it is held; the caller tries again at the next barrier.
  bool CycleCollector::try_register_candidate(alaska::Mapping *m) {
    auto &sh = shard_for(m);
    if (sh.lock.try_lock() != 0) return false;
    if (not sh.buffered.contains(m)) {
      sh.buffered.add(m);
      sh.roots.push(m);
      __atomic_fetch_add(&total_buffered, 1, __ATOMIC_RELAXED);
    }
    sh.lock.unlock();
    return true;
  }

  void CycleCollector::forget(alaska::Mapping *m) {
    if (m == nullptr) return;
    // Fast path: nothing is buffered anywhere, so there is nothing to forget. Keeps
    // the common hfree path off the shard locks entirely.
    if (__atomic_load_n(&total_buffered, __ATOMIC_RELAXED) == 0) return;
    auto &sh = shard_for(m);
    alaska::NoStopRegion ns;
    ck::scoped_lock l(sh.lock);
    if (sh.buffered.remove(m)) {
      // The (now stale) entry is left in sh.roots; the collect() drain skips any
      // root no longer present in sh.buffered, so it never gets traced.
      __atomic_fetch_sub(&total_buffered, 1, __ATOMIC_RELAXED);
    }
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
      // trial deletion) or if it is currently pinned -- i.e. reachable directly
      // from a thread stack, which the barrier marked for us. Stack references
      // are not counted in the refcount (deferred reference counting, cf.
      // Deutsch & Bobrow), so pinning is how we see them here. The present
      // bitmap adds the roots pinning does not see, such as globals.
      if (s->get_refcount() > 0 || is_root(s)) {
        // Live only by a root the count does not see: nothing tells the collector
        // when that root goes, so it is watched (see recheck_roots).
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

  bool CycleCollector::is_root(alaska::Mapping *m) {
    return m->is_pinned() || (&alaska_gc_present_test && alaska_gc_present_test(m->to_handle()));
  }

  void CycleCollector::recheck_roots(void) {
    ck::vec<alaska::Mapping *> gone;
    watched_roots.each([&](alaska::Mapping *s) {
      // Freed, recycled or at 0 (the zero-refcount set has it then), or still a
      // root: done with it, or not yet. A recycled slot made a candidate is only
      // a wasted trace.
      if (!is_collectable(s) || s->get_refcount() == 0) {
        gone.push(s);
      } else if (!is_root(s) && try_register_candidate(s)) {
        gone.push(s);
      }
    });
    for (auto *s : gone)
      watched_roots.remove(s);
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

  size_t CycleCollector::collect(alaska::ThreadCache &tc) {
    ck::vec<alaska::Mapping *> to_free;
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
        if (sh.lock.try_lock() != 0) continue;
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

    if (colors.size() == 0) colors.clear();

    // A cycle that only a pin or a global kept alive this time is garbage once it goes,
    // with no count changing to make it a candidate again: watch its root.
    for (auto *s : uncounted_roots)
      if (s->get_refcount() > 0) watched_roots.add(s);

    // Hand the reclaimed handles to the stackscan reclaim path. reclaim() takes the
    // (separate) nullcount lock; we are still inside the barrier, so the world
    // remains stopped and this is safe.
    size_t freed = 0;
    for (auto *s : to_free) {
      reclaim(tc, s);
      freed++;
    }
    num_collected += freed;
    return freed;
  }

}  // namespace alaska
