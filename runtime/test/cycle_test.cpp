#include <gtest/gtest.h>
#include <alaska.h>
#include "alaska/util/Logger.hpp"
#include "gtest/gtest.h"

#include <alaska/core/Runtime.hpp>
#include <alaska/core/ThreadCache.hpp>
#include <alaska/core/CycleCollector.hpp>
#include <alaska/handles/gc_bitmaps.hpp>

#include <map>
#include <set>
#include <vector>
#include <string.h>

// Unit tests for Anchorage's cycle collector (Bacon & Rajan trial deletion).
//
// These exercise the *algorithm* directly on a synthetic object graph, so they
// do not depend on how a handle's object is laid out in the heap. The collector
// reaches the heap only through three virtual hooks (visit_children,
// is_collectable, reclaim); we override them here to describe a graph by hand.
// The reference counts that drive the algorithm are kept in the real `Mapping`
// nodes, exactly as in production.

namespace {

  class TestCollector : public alaska::CycleCollector {
   public:
    using alaska::CycleCollector::CycleCollector;

    // edges[m] = the handles m references. An edge from -> to contributes 1 to
    // to's reference count (see CycleTest::link).
    std::map<alaska::Mapping *, std::vector<alaska::Mapping *>> edges;
    std::set<alaska::Mapping *> freed;

   protected:
    void visit_children(alaska::ThreadCache &, alaska::Mapping *m,
        ck::vec<alaska::Mapping *> &out) override {
      auto it = edges.find(m);
      if (it == edges.end()) return;
      for (auto *c : it->second) {
        if (freed.find(c) == freed.end()) out.push(c);
      }
    }

    bool is_collectable(alaska::Mapping *m) override {
      return m != nullptr && freed.find(m) == freed.end();
    }

    void reclaim(alaska::ThreadCache &, alaska::Mapping *m) override { freed.insert(m); }
  };

}  // namespace


class CycleTest : public ::testing::Test {
 public:
  void SetUp() override {
    alaska::set_log_level(LOG_WARN);
    tc = runtime.new_threadcache();
    coll = new TestCollector(runtime);
  }
  void TearDown() override {
    delete coll;
    runtime.del_threadcache(tc);
  }

  // A fresh handle: refcount 0, no color, no flags (just like halloc resets it).
  alaska::Mapping *node() {
    EXPECT_LT(used, (int)(sizeof(storage) / sizeof(storage[0])));
    auto *m = &storage[used++];
    memset(m, 0, sizeof(*m));
    return m;
  }

  // An internal edge from -> to: record it and bump to's refcount, exactly as
  // the compiler's store barrier (alaska_inc_refcount) would on a heap store.
  void link(alaska::Mapping *from, alaska::Mapping *to) {
    coll->edges[from].push_back(to);
    to->inc_refcount();
  }

  bool is_freed(alaska::Mapping *m) { return coll->freed.find(m) != coll->freed.end(); }

  // On the zero-refcount set: the bitmap bit and the mapping's hint agree.
  bool on_nullcount(alaska::Mapping *m) {
    ck::vec<alaska::Mapping *> all;
    alaska::gc::nullcount_bm_collect(all);
    bool found = false;
    for (auto *x : all)
      if (x == m) found = true;
    EXPECT_EQ(found, m->is_on_nullcount());
    return found;
  }

  // A real heap object of `size` bytes, zeroed to its slot end.
  void *object(size_t size) {
    void *h = tc->halloc(size);
    void *p = alaska::Mapping::is_handle(h) ? alaska::Mapping::from_handle(h)->get_pointer() : h;
    memset(p, 0, tc->get_size(h));
    return h;
  }
  void **words(void *h) {
    return (void **)(alaska::Mapping::is_handle(h) ? alaska::Mapping::from_handle(h)->get_pointer()
                                                   : h);
  }
  alaska::Mapping *map(void *h) { return alaska::Mapping::from_handle(h); }
  // A heap store of `to` into word `i` of `from`, counted as the store barrier would.
  void store(void *from, int i, void *to) {
    words(from)[i] = to;
    map(to)->inc_refcount();
  }
  // Free a heap object after dropping what it holds.
  void release(void *h) {
    memset(words(h), 0, tc->get_size(h));
    tc->hfree(h);
  }

  alaska::Mapping storage[64];
  int used = 0;
  TestCollector *coll;
  alaska::ThreadCache *tc;
  alaska::Runtime runtime;
};


// A pure garbage cycle (two handles that only reference each other, nothing
// else) must be reclaimed.
TEST_F(CycleTest, GarbageCycleIsCollected) {
  auto *a = node();
  auto *b = node();
  link(a, b);
  link(b, a);
  // Each ends with refcount 1: exactly its single internal in-edge.
  ASSERT_EQ(a->get_refcount(), 1u);
  ASSERT_EQ(b->get_refcount(), 1u);

  coll->register_candidate(a);
  coll->register_candidate(b);
  ASSERT_EQ(coll->candidate_count(), 2u);

  size_t reclaimed = coll->collect(*tc);

  ASSERT_EQ(reclaimed, 2u);
  ASSERT_TRUE(is_freed(a));
  ASSERT_TRUE(is_freed(b));
  ASSERT_EQ(coll->candidate_count(), 0u);
  ASSERT_EQ(coll->total_collected(), 2u);
}


// The same cycle, but reachable from an outside reference, must NOT be
// collected, and trial deletion must restore refcounts exactly.
TEST_F(CycleTest, LiveCycleIsPreserved) {
  auto *a = node();
  auto *b = node();
  link(a, b);
  link(b, a);
  a->inc_refcount();  // an external reference keeping the cycle alive
  ASSERT_EQ(a->get_refcount(), 2u);
  ASSERT_EQ(b->get_refcount(), 1u);

  coll->register_candidate(a);
  coll->register_candidate(b);

  size_t reclaimed = coll->collect(*tc);

  ASSERT_EQ(reclaimed, 0u);
  ASSERT_FALSE(is_freed(a));
  ASSERT_FALSE(is_freed(b));
  ASSERT_EQ(a->get_refcount(), 2u);
  ASSERT_EQ(b->get_refcount(), 1u);
}


// A pinned handle is a live stack root: a cycle reachable from it must survive
// even though its refcount alone would look like garbage. Stack references are
// not counted in the refcount (deferred RC), so the barrier's pin flag is how
// the collector sees them.
TEST_F(CycleTest, PinnedCycleIsPreserved) {
  auto *a = node();
  auto *b = node();
  link(a, b);
  link(b, a);
  a->set_pinned(true);

  coll->register_candidate(a);
  coll->register_candidate(b);

  size_t reclaimed = coll->collect(*tc);

  ASSERT_EQ(reclaimed, 0u);
  ASSERT_FALSE(is_freed(a));
  ASSERT_FALSE(is_freed(b));
  ASSERT_EQ(a->get_refcount(), 1u);
  ASSERT_EQ(b->get_refcount(), 1u);

  a->set_pinned(false);
}


// A self-referential handle (a -> a) is the smallest possible garbage cycle.
TEST_F(CycleTest, SelfLoopIsCollected) {
  auto *a = node();
  link(a, a);
  ASSERT_EQ(a->get_refcount(), 1u);

  coll->register_candidate(a);
  size_t reclaimed = coll->collect(*tc);

  ASSERT_EQ(reclaimed, 1u);
  ASSERT_TRUE(is_freed(a));
}


// A longer garbage cycle (a -> b -> c -> a) that also points at a live object d
// (d -> c edge plus an external reference). The cycle is reclaimed; d survives,
// and its refcount drops to just its external reference once the cycle's edge
// to it is gone.
TEST_F(CycleTest, LongCycleWithLiveTail) {
  auto *a = node();
  auto *b = node();
  auto *c = node();
  auto *d = node();

  link(a, b);
  link(b, c);
  link(c, a);
  link(c, d);       // edge into the live tail
  d->inc_refcount();  // d: 1 (from c) + 1 (external) = 2

  coll->register_candidate(a);
  coll->register_candidate(b);
  coll->register_candidate(c);

  size_t reclaimed = coll->collect(*tc);

  ASSERT_EQ(reclaimed, 3u);
  ASSERT_TRUE(is_freed(a));
  ASSERT_TRUE(is_freed(b));
  ASSERT_TRUE(is_freed(c));
  ASSERT_FALSE(is_freed(d));
  // The c->d edge is gone with the cycle, so d keeps only its external ref.
  ASSERT_EQ(d->get_refcount(), 1u);
}


// Two independent garbage cycles registered together are both collected.
TEST_F(CycleTest, TwoDisjointCycles) {
  auto *a = node();
  auto *b = node();
  auto *c = node();
  auto *d = node();
  link(a, b);
  link(b, a);
  link(c, d);
  link(d, c);

  coll->register_candidate(a);
  coll->register_candidate(b);
  coll->register_candidate(c);
  coll->register_candidate(d);

  size_t reclaimed = coll->collect(*tc);

  ASSERT_EQ(reclaimed, 4u);
  ASSERT_TRUE(is_freed(a));
  ASSERT_TRUE(is_freed(b));
  ASSERT_TRUE(is_freed(c));
  ASSERT_TRUE(is_freed(d));
}


// End-to-end through the real heap: allocate two real handles that reference
// each other, then let the *real* collector (runtime.cycle_collector) scan the
// objects, prove the cycle is garbage, and hfree it. This exercises the
// conservative object scan and the real free path, not the synthetic seam.
TEST_F(CycleTest, HeapGarbageCycleIsCollected) {
  void *ha = tc->halloc(64);
  void *hb = tc->halloc(64);
  ASSERT_NE(ha, nullptr);
  ASSERT_NE(hb, nullptr);
  auto *a = alaska::Mapping::from_handle_safe(ha);
  auto *b = alaska::Mapping::from_handle_safe(hb);
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);
  ASSERT_FALSE(a->is_free());
  ASSERT_FALSE(b->is_free());

  // Zero the objects, then store each handle into the other (a <-> b) and bump
  // refcounts as the compiler's store barrier would.
  memset(a->get_pointer(), 0, tc->get_size(ha));
  memset(b->get_pointer(), 0, tc->get_size(hb));
  ((void **)a->get_pointer())[0] = hb;
  b->inc_refcount();
  ((void **)b->get_pointer())[0] = ha;
  a->inc_refcount();
  ASSERT_EQ(a->get_refcount(), 1u);
  ASSERT_EQ(b->get_refcount(), 1u);

  runtime.cycle_collector.register_candidate(a);
  runtime.cycle_collector.register_candidate(b);

  // Single-threaded test: the "world" is already stopped, so we can collect
  // directly without a barrier manager.
  size_t reclaimed = runtime.cycle_collector.collect(*tc);

  // Both members of the garbage cycle are on the collector's garbage list at
  // refcount 0, still allocated, and not on the zero-refcount set: the barrier
  // frees them right after, without dec-on-free.
  ASSERT_EQ(reclaimed, 2u);
  ASSERT_EQ(runtime.cycle_collector.total_collected(), 2u);
  ASSERT_EQ(runtime.cycle_collector.candidate_count(), 0u);
  EXPECT_EQ(a->get_refcount(), 0u);
  EXPECT_EQ(b->get_refcount(), 0u);
  EXPECT_TRUE(runtime.handle_table.is_live_handle(a));
  EXPECT_TRUE(runtime.handle_table.is_live_handle(b));
  EXPECT_FALSE(on_nullcount(a));
  EXPECT_FALSE(on_nullcount(b));
  ck::vec<alaska::Mapping *> garbage;
  runtime.cycle_collector.take_garbage(garbage);
  ASSERT_EQ(garbage.size(), 2);
  EXPECT_TRUE((garbage[0] == a && garbage[1] == b) || (garbage[0] == b && garbage[1] == a));

  tc->hfree(ha);
  tc->hfree(hb);
  EXPECT_FALSE(on_nullcount(a));
  EXPECT_FALSE(on_nullcount(b));
}


// A handle that is forgotten (freed through the normal path) before collection
// must not be treated as a candidate.
TEST_F(CycleTest, ForgottenHandleIsDropped) {
  auto *a = node();
  auto *b = node();
  link(a, b);
  link(b, a);

  coll->register_candidate(a);
  coll->register_candidate(b);
  ASSERT_EQ(coll->candidate_count(), 2u);

  // b is freed elsewhere; the collector is told to forget it.
  coll->freed.insert(b);
  coll->forget(b);
  ASSERT_EQ(coll->candidate_count(), 1u);

  size_t reclaimed = coll->collect(*tc);
  // With b gone, a is no longer part of a cycle, so nothing new is collected.
  ASSERT_EQ(reclaimed, 0u);
  ASSERT_FALSE(is_freed(a));
}


// A cycle a <-> b held by a raw (>= 4 KB) object is live: the raw object is not
// a graph node, so its reference stays an external count through trial deletion.
TEST_F(CycleTest, HeapCycleHeldByRawObjectIsPreserved) {
  void *ha = object(64), *hb = object(64);
  void *raw = object(8192);
  ASSERT_FALSE(alaska::Mapping::is_handle(raw));
  store(ha, 0, hb);
  store(hb, 0, ha);
  store(raw, 7, ha);
  runtime.cycle_collector.register_candidate(map(ha));
  runtime.cycle_collector.register_candidate(map(hb));

  EXPECT_EQ(runtime.cycle_collector.collect(*tc), 0u);
  EXPECT_EQ(map(ha)->get_refcount(), 2u);
  EXPECT_EQ(map(hb)->get_refcount(), 1u);
  EXPECT_FALSE(on_nullcount(map(ha)));
  EXPECT_FALSE(on_nullcount(map(hb)));

  release(raw);
  map(ha)->dec_refcount();
  release(ha);
  release(hb);
}


// The same cycle kept alive by a pinned member, or by a count from outside the
// heap, survives with its refcounts restored.
TEST_F(CycleTest, HeapCycleHeldByPinOrExternalCountIsPreserved) {
  for (int pinned = 0; pinned < 2; pinned++) {
    void *ha = object(64), *hb = object(64);
    store(ha, 0, hb);
    store(hb, 0, ha);
    if (pinned)
      map(ha)->set_pinned(true);
    else
      map(ha)->inc_refcount();
    runtime.cycle_collector.register_candidate(map(ha));
    runtime.cycle_collector.register_candidate(map(hb));

    EXPECT_EQ(runtime.cycle_collector.collect(*tc), 0u);
    EXPECT_EQ(map(ha)->get_refcount(), pinned ? 1u : 2u);
    EXPECT_EQ(map(hb)->get_refcount(), 1u);
    EXPECT_FALSE(on_nullcount(map(ha)));
    EXPECT_FALSE(on_nullcount(map(hb)));

    if (pinned)
      map(ha)->set_pinned(false);
    else
      map(ha)->dec_refcount();
    release(ha);
    release(hb);
  }
}


// A self-loop on the heap is collected; it and a collected 2-cycle give their
// slots back, at refcount 0, once freed.
TEST_F(CycleTest, CollectedSlotsAreReusable) {
  void *ha = object(64), *hb = object(64), *hs = object(64);
  store(ha, 0, hb);
  store(hb, 0, ha);
  store(hs, 1, hs);
  for (void *h : {ha, hb, hs})
    runtime.cycle_collector.register_candidate(map(h));

  EXPECT_EQ(runtime.cycle_collector.collect(*tc), 3u);
  for (void *h : {ha, hb, hs}) {
    EXPECT_EQ(map(h)->get_refcount(), 0u);
    EXPECT_FALSE(on_nullcount(map(h)));
  }
  // What the barrier does with them: free, without a second dec of what they
  // hold (trial deletion already took those edges out).
  ck::vec<alaska::Mapping *> garbage;
  runtime.cycle_collector.take_garbage(garbage);
  EXPECT_EQ(garbage.size(), 3);
  for (auto *m : garbage)
    tc->hfree(m->to_handle());

  int reused = 0;
  ck::vec<void *> fresh;
  for (int k = 0; k < 4096 && reused < 3; k++) {
    void *h = tc->halloc(64);
    fresh.push(h);
    if (h == ha || h == hb || h == hs) {
      reused++;
      EXPECT_EQ(map(h)->get_refcount(), 0u);
      EXPECT_FALSE(on_nullcount(map(h)));
    }
  }
  EXPECT_EQ(reused, 3);
  for (void *h : fresh)
    tc->hfree(h);
}


// hfree takes a buffered candidate out of the collector before its slot recycles.
TEST_F(CycleTest, HfreeForgetsTheCandidate) {
  void *h = object(64);
  map(h)->inc_refcount();
  runtime.cycle_collector.register_candidate(map(h));
  ASSERT_EQ(runtime.cycle_collector.candidate_count(), 1u);
  map(h)->dec_refcount();
  tc->hfree(h);
  EXPECT_EQ(runtime.cycle_collector.candidate_count(), 0u);
  EXPECT_EQ(runtime.cycle_collector.collect(*tc), 0u);
}


// A cycle member only the barrier's conservative scan found (present) is a root:
// nothing in its cycle is garbage, and no count changes.
TEST_F(CycleTest, PresentMemberKeepsItsCycle) {
  void *ha = object(64), *hb = object(64);
  store(ha, 0, hb);
  store(hb, 0, ha);
  runtime.cycle_collector.register_candidate(map(ha));
  runtime.cycle_collector.register_candidate(map(hb));
  alaska::gc::present_clear();
  alaska::gc::present_mark(map(ha));

  EXPECT_EQ(runtime.cycle_collector.collect(*tc, true), 0u);
  EXPECT_EQ(map(ha)->get_refcount(), 1u);
  EXPECT_EQ(map(hb)->get_refcount(), 1u);
  // a is watched, not traced again at every collection while it is marked...
  EXPECT_EQ(runtime.cycle_collector.candidate_count(), 0u);
  EXPECT_EQ(runtime.cycle_collector.watched_count(), 1u);
  for (int i = 0; i < 3; i++) {
    runtime.cycle_collector.recheck_roots(true);
    EXPECT_EQ(runtime.cycle_collector.candidate_count(), 0u);
  }

  // ...and once its mark goes, no count changing, it is a candidate again: the
  // cycle is garbage.
  alaska::gc::present_clear();
  runtime.cycle_collector.recheck_roots(true);
  EXPECT_EQ(runtime.cycle_collector.candidate_count(), 1u);
  EXPECT_EQ(runtime.cycle_collector.watched_count(), 0u);
  EXPECT_EQ(runtime.cycle_collector.collect(*tc, true), 2u);
  ck::vec<alaska::Mapping *> garbage;
  runtime.cycle_collector.take_garbage(garbage);
  for (auto *m : garbage)
    tc->hfree(m->to_handle());
}


// A garbage member's edge to an object outside the cycle stays taken out. An
// object left at 0 that way (a stack holds it) goes on the zero-refcount set; one
// still above 0 becomes a candidate.
TEST_F(CycleTest, GarbageMembersChildrenAreRoutedAsByADecrement) {
  void *ha = object(64), *hb = object(64), *hz = object(64), *hl = object(64);
  store(ha, 0, hb);
  store(hb, 0, ha);
  store(hb, 1, hz);  // z: only b, and a stack
  store(hb, 2, hl);  // l: b, and an outside count
  map(hl)->inc_refcount();
  runtime.cycle_collector.register_candidate(map(ha));
  runtime.cycle_collector.register_candidate(map(hb));
  alaska::gc::present_clear();
  alaska::gc::present_mark(map(hz));

  EXPECT_EQ(runtime.cycle_collector.collect(*tc, true), 2u);
  EXPECT_EQ(map(hz)->get_refcount(), 0u);
  EXPECT_TRUE(on_nullcount(map(hz)));
  EXPECT_EQ(map(hl)->get_refcount(), 1u);
  EXPECT_FALSE(on_nullcount(map(hl)));
  EXPECT_EQ(runtime.cycle_collector.candidate_count(), 1u);

  ck::vec<alaska::Mapping *> garbage;
  runtime.cycle_collector.take_garbage(garbage);
  for (auto *m : garbage)
    tc->hfree(m->to_handle());
  map(hl)->dec_refcount();
  tc->hfree(hz);
  tc->hfree(hl);
}
