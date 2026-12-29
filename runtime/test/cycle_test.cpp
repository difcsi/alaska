#include <gtest/gtest.h>
#include <alaska.h>
#include "alaska/Logger.hpp"
#include "gtest/gtest.h"

#include <alaska/Runtime.hpp>
#include <alaska/ThreadCache.hpp>
#include <alaska/CycleCollector.hpp>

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
    // Leave proven members to the default reclaim, which lists them in `proven`.
    bool keep_proven = false;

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

    void reclaim(alaska::ThreadCache &tc, alaska::Mapping *m) override {
      if (keep_proven) alaska::CycleCollector::reclaim(tc, m);
      else freed.insert(m);
    }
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


// A proven member's out-edges are gone after collection, even the one to a live
// object (so its reclaim must not drop them again), and restore_proven puts every
// one of them back.
TEST_F(CycleTest, ProvenMembersRestore) {
  auto *a = node();
  auto *b = node();
  auto *l = node();
  link(a, b);
  link(b, a);
  link(b, l);
  l->inc_refcount();  // l is also held from outside
  coll->keep_proven = true;
  coll->register_candidate(a);

  ASSERT_EQ(coll->collect(*tc), 2u);
  ASSERT_EQ(coll->proven.size(), 2);
  ASSERT_EQ(a->get_refcount(), 0u);
  ASSERT_EQ(b->get_refcount(), 0u);
  ASSERT_EQ(l->get_refcount(), 1u);

  coll->restore_proven(*tc);
  ASSERT_EQ(coll->proven.size(), 0);
  ASSERT_EQ(a->get_refcount(), 1u);
  ASSERT_EQ(b->get_refcount(), 1u);
  ASSERT_EQ(l->get_refcount(), 2u);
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


// The same cycle once the pin goes: no count changes, so nothing buffers a
// member again, but the collector watched a and makes it a candidate itself.
TEST_F(CycleTest, UnpinnedCycleIsCollected) {
  auto *a = node();
  auto *b = node();
  link(a, b);
  link(b, a);
  a->set_pinned(true);
  coll->register_candidate(a);
  coll->register_candidate(b);

  ASSERT_EQ(coll->collect(*tc), 0u);
  ASSERT_EQ(coll->candidate_count(), 0u);
  ASSERT_EQ(coll->watched_count(), 1u);
  // Still pinned: still watched, not a candidate.
  coll->recheck_roots();
  ASSERT_EQ(coll->candidate_count(), 0u);
  ASSERT_EQ(coll->watched_count(), 1u);

  a->set_pinned(false);
  coll->recheck_roots();
  ASSERT_EQ(coll->candidate_count(), 1u);
  ASSERT_EQ(coll->watched_count(), 0u);
  ASSERT_EQ(coll->collect(*tc), 2u);
  ASSERT_TRUE(is_freed(a));
  ASSERT_TRUE(is_freed(b));
}


// A watched node that is freed meanwhile just leaves the watch set.
TEST_F(CycleTest, FreedWatchedRootIsDropped) {
  auto *a = node();
  auto *b = node();
  link(a, b);
  link(b, a);
  a->set_pinned(true);
  coll->register_candidate(a);
  ASSERT_EQ(coll->collect(*tc), 0u);
  ASSERT_EQ(coll->watched_count(), 1u);

  a->set_pinned(false);
  coll->freed.insert(a);
  coll->recheck_roots();
  ASSERT_EQ(coll->watched_count(), 0u);
  ASSERT_EQ(coll->candidate_count(), 0u);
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

  // Both members of the garbage cycle are hfree'd. (We assert on the collector's
  // result rather than is_free(): once a handle is freed its slot is reused as a
  // free-list link, so is_free() no longer reflects it.)
  ASSERT_EQ(reclaimed, 2u);
  ASSERT_EQ(runtime.cycle_collector.total_collected(), 2u);
  ASSERT_EQ(runtime.cycle_collector.candidate_count(), 0u);
}


// The collector's table against a std::map: entries, their tags, removal, growth.
TEST(CandidateSetTest, MatchesAMap) {
  static alaska::Mapping pool[3000];
  alaska::CandidateSet set;
  std::map<alaska::Mapping *, unsigned> model;
  unsigned long x = 1;
  auto next = [&](unsigned long n) { x = x * 6364136223846793005UL + 1442695040888963407UL; return (x >> 33) % n; };
  for (int step = 0; step < 200000; step++) {
    auto *m = &pool[next(3000)];
    unsigned tag = next(8);
    switch (next(8)) {
      case 0:
        ASSERT_EQ(set.add(m, tag), model.emplace(m, tag).second);
        break;
      case 1:
      case 2:
        set.set(m, tag);
        model[m] = tag;
        break;
      case 3:
      case 4:
        ASSERT_EQ(set.remove(m), model.erase(m) == 1);
        break;
      case 5:
        if (next(20000) == 0) set.clear(), model.clear();
        break;
      default:
        ASSERT_EQ(set.contains(m), model.count(m) == 1);
        ASSERT_EQ(set.tag(m), model.count(m) ? model[m] : 0u);
    }
    ASSERT_EQ(set.size(), model.size());
  }
  std::map<alaska::Mapping *, unsigned> seen;
  set.each([&](alaska::Mapping *m) { seen[m] = set.tag(m); });
  ASSERT_EQ(seen, model);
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


#if ALASKA_ENABLE_DEFER_RC
// A logged increment that lifts a handle off 0 makes it a cycle candidate: the
// (eager) decrement it precedes in program order landed on 0 instead of above it,
// and so registered none.
TEST_F(CycleTest, DrainLiftingOffZeroRegistersCandidate) {
  auto *a = node();
  a->set_on_nullcount(true);
  ASSERT_TRUE(tc->defer_inc(a));
  tc->drain_inc();
  EXPECT_EQ(a->get_refcount(), 1u);
  EXPECT_EQ(runtime.cycle_collector.candidate_count(), 1u);
}
#endif
