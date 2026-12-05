#include <gtest/gtest.h>
#include <alaska.h>
#include <string.h>

#if ALASKA_ENABLE_REFCOUNT
#if ALASKA_ENABLE_CYCLE_COLLECTION

// Plain C, not compiled by alaska: reach a handle's object through alaska_translate.
static void **words_of(void *h) { return (void **)alaska_translate(h); }

static bool nullcount_has(void *h) {
  size_t n = alaska_nullcount_snapshot(nullptr, 0);
  void **all = (void **)calloc(n + 1, sizeof(void *));
  n = alaska_nullcount_snapshot(all, n + 1);
  bool found = false;
  for (size_t i = 0; i < n; i++)
    if (all[i] == h) found = true;
  free(all);
  return found;
}

// A heap store of `to` into word `i` of `from`, through the store barrier.
static void store(void *from, int i, void *to) {
  words_of(from)[i] = to;
  alaska_inc_refcount(to);
}

// A count dropped to a non-zero value makes the handle a cycle candidate.
static void make_candidate(void *h) {
  alaska_inc_refcount(h);
  alaska_dec_refcount(h);
}

// Free an object after dropping what it holds (it was proven garbage, or the
// test is done with it).
static void release(void *h) {
  memset(words_of(h), 0, alaska_usable_size(h));
  alaska_hfree(h);
}

class Cycles : public ::testing::Test {
 public:
  // Start from an empty candidate set: other tests leave their own behind.
  void SetUp() override { alaska_collect_cycles(); }
};

TEST_F(Cycles, GarbageCycleIsProvenGarbage) {
  void *a = alaska_halloc(32), *b = alaska_halloc(32);
  store(a, 0, b);
  store(b, 0, a);
  make_candidate(a);
  make_candidate(b);
  EXPECT_EQ(alaska_cycle_candidate_count(), 2ul);
  unsigned long before = alaska_cycles_collected();

  EXPECT_EQ(alaska_collect_cycles(), 2ul);
  EXPECT_EQ(alaska_cycles_collected(), before + 2);
  EXPECT_EQ(alaska_cycle_candidate_count(), 0ul);
  for (void *h : {a, b}) {
    EXPECT_EQ(alaska_get_refcount(h), 0ul);
    EXPECT_FALSE(nullcount_has(h));  // the collector's own list, not the set
  }
  release(a);
  release(b);
  EXPECT_FALSE(nullcount_has(a));
  EXPECT_FALSE(nullcount_has(b));
}

TEST_F(Cycles, SelfCycleIsCollected) {
  void *a = alaska_halloc(32);
  store(a, 3, a);
  make_candidate(a);
  EXPECT_EQ(alaska_collect_cycles(), 1ul);
  EXPECT_EQ(alaska_get_refcount(a), 0ul);
  EXPECT_FALSE(nullcount_has(a));
  release(a);
}

TEST_F(Cycles, CycleHeldByARawObjectIsLive) {
  void *a = alaska_halloc(32), *b = alaska_halloc(32);
  void *raw = alaska_halloc(8192);
  ASSERT_FALSE(alaska_is_handle(raw));
  store(a, 0, b);
  store(b, 0, a);
  ((void **)raw)[100] = a;
  alaska_inc_refcount(a);
  make_candidate(a);
  make_candidate(b);

  EXPECT_EQ(alaska_collect_cycles(), 0ul);
  EXPECT_EQ(alaska_get_refcount(a), 2ul);
  EXPECT_EQ(alaska_get_refcount(b), 1ul);
  EXPECT_FALSE(nullcount_has(a));
  EXPECT_FALSE(nullcount_has(b));

  alaska_hfree(raw);  // drops its count on a
  EXPECT_EQ(alaska_get_refcount(a), 1ul);
  release(a);
  release(b);
}

TEST_F(Cycles, CycleHeldByAPinIsLive) {
  void *a = alaska_halloc(32), *b = alaska_halloc(32);
  store(a, 0, b);
  store(b, 0, a);
  make_candidate(a);
  make_candidate(b);
  alaska_pin(b);

  EXPECT_EQ(alaska_collect_cycles(), 0ul);
  EXPECT_EQ(alaska_get_refcount(a), 1ul);
  EXPECT_EQ(alaska_get_refcount(b), 1ul);

  alaska_unpin(b);
  release(a);
  release(b);
}

TEST_F(Cycles, CycleWithAnExternalCountIsLive) {
  void *a = alaska_halloc(32), *b = alaska_halloc(32);
  store(a, 0, b);
  store(b, 0, a);
  alaska_inc_refcount(b);  // e.g. a global the store barrier counted
  make_candidate(a);
  make_candidate(b);

  EXPECT_EQ(alaska_collect_cycles(), 0ul);
  EXPECT_EQ(alaska_get_refcount(a), 1ul);
  EXPECT_EQ(alaska_get_refcount(b), 2ul);

  alaska_dec_refcount(b);
  release(a);
  release(b);
}

TEST_F(Cycles, MemberOnTheDeferredQueueIsFreedOnce) {
  // b is held by a and by an outside count, which drops: b is a candidate. Then a
  // is freed, so it waits in the deferred queue with its dec of b recorded.
  void *a = alaska_halloc(32), *b = alaska_halloc(32);
  store(a, 0, b);
  store(b, 0, a);
  alaska_inc_refcount(b);
  alaska_dec_refcount(b);
  alaska_hfree(a);
  EXPECT_EQ(alaska_get_refcount(b), 1ul);  // queued, not yet dropped

  // The queue drains before the collection: a is freed by the drain alone, and
  // b, at zero, is on the zero-refcount set rather than a cycle member.
  EXPECT_EQ(alaska_collect_cycles(), 0ul);
  EXPECT_EQ(alaska_get_refcount(b), 0ul);
  EXPECT_TRUE(nullcount_has(b));
  EXPECT_FALSE(nullcount_has(a));
  EXPECT_EQ(alaska_cycle_candidate_count(), 0ul);
  release(b);
}

#else

TEST(Cycles, StubsReturnZero) {
  void *a = alaska_halloc(32);
  alaska_inc_refcount(a);
  alaska_inc_refcount(a);
  alaska_dec_refcount(a);
  EXPECT_EQ(alaska_cycle_candidate_count(), 0ul);
  EXPECT_EQ(alaska_collect_cycles(), 0ul);
  EXPECT_EQ(alaska_cycles_collected(), 0ul);
  alaska_dec_refcount(a);
  alaska_hfree(a);
}

#endif
#endif
