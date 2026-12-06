#include <gtest/gtest.h>
#include <alaska.h>
#include <string.h>
#include <vector>
#include <atomic>
#include <thread>

#if ALASKA_ENABLE_REFCOUNT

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

// alaska_hfree queues the free and its children's decs. Free small objects until
// a parent's dec lands: the queue's backpressure, or a periodic barrier, drains it.
static bool drain_deferred_frees(void) {
  void *child = alaska_halloc(8);
  void *parent = alaska_halloc(8);
  alaska_inc_refcount(child);
  words_of(parent)[0] = child;
  alaska_hfree(parent);
  bool drained = false;
  for (int i = 0; i < 2 * 8192 && !drained; i++) {
    alaska_hfree(alaska_halloc(8));
    drained = alaska_get_refcount(child) == 0;
  }
  alaska_hfree(child);
  return drained;
}

TEST(Refcount, IncDecOnHandle) {
  void *h = alaska_halloc(32);
  alaska_inc_refcount(h); alaska_inc_refcount(h);
  EXPECT_EQ(alaska_get_refcount(h), 2ul);
  alaska_dec_refcount(h); EXPECT_EQ(alaska_get_refcount(h), 1ul);
  alaska_dec_refcount(h);
  alaska_hfree(h);
}

TEST(Refcount, NonHandlesAreIgnored) {
  int on_stack; void *raw = alaska_halloc(8192);             // raw: >= 4 KB
  // A word with bit 63 set that names no handle: misaligned, and far past the table.
  void *garbage[] = {(void *)0x8000000000000001ul, (void *)0xbffffffffffffff8ul};
  for (void *p : {(void *)nullptr, (void *)&on_stack, raw, garbage[0], garbage[1]}) {
    alaska_inc_refcount(p); alaska_dec_refcount(p);
    EXPECT_EQ(alaska_get_refcount(p), 0ul);
    alaska_pin(p); alaska_unpin(p); EXPECT_EQ(alaska_is_pinned(p), 0);
  }
  alaska_hfree(raw);
}

TEST(Refcount, IsHandle) {
  void *h = alaska_halloc(32);
  void *raw = alaska_halloc(8192);
  EXPECT_TRUE(alaska_is_handle(h));
  EXPECT_FALSE(alaska_is_handle(raw));
  EXPECT_FALSE(alaska_is_handle(nullptr));
  alaska_hfree(raw);
  alaska_hfree(h);
}

TEST(Refcount, FreedHandleIsNotCounted) {
  // The store barriers validate a word before touching it: a stale handle names
  // a free slot (or its free-list link) and must be left alone.
  void *h = alaska_halloc(32);
  alaska_hfree_now(h);
  ASSERT_TRUE(drain_deferred_frees());
  alaska_inc_refcount(h);
  alaska_dec_refcount(h);
  void *again = alaska_halloc(32);
  EXPECT_EQ(alaska_get_refcount(again), 0ul);
  alaska_hfree(again);
}

TEST(Refcount, NullcountSetAddAndForget) {
  void *h = alaska_halloc(32);
  int before = alaska_nullcount_map_size();
  alaska_nullcount_add(h);
  EXPECT_EQ(alaska_nullcount_map_size(), before + 1);
  EXPECT_TRUE(nullcount_has(h));
  alaska_nullcount_forget(h);
  EXPECT_EQ(alaska_nullcount_map_size(), before);
  EXPECT_FALSE(nullcount_has(h));
  alaska_hfree(h);
}

#if ALASKA_ENABLE_CYCLE_COLLECTION
TEST(Refcount, DecToZeroIsOnNullcountUntilResurrected) {
  void *h = alaska_halloc(32);
  alaska_inc_refcount(h);
  alaska_dec_refcount(h);
  EXPECT_TRUE(nullcount_has(h));
  alaska_inc_refcount(h);
  EXPECT_FALSE(nullcount_has(h));
  EXPECT_EQ(alaska_get_refcount(h), 1ul);
  alaska_dec_refcount(h);
  alaska_hfree(h);
  EXPECT_FALSE(nullcount_has(h));
}
#endif

TEST(Refcount, DecChildrenDropsWhatAnObjectHolds) {
  void *a = alaska_halloc(16), *b = alaska_halloc(16);
  void *parent = alaska_halloc(4 * sizeof(void *));
  alaska_inc_refcount(a); alaska_inc_refcount(a);
  alaska_inc_refcount(b);
  void **w = words_of(parent);
  w[0] = a; w[1] = (void *)0x1234; w[2] = b; w[3] = (void *)(~0UL);  // junk is skipped
  alaska_hfree_dec_children(parent);
  EXPECT_EQ(alaska_get_refcount(a), 1ul);
  EXPECT_EQ(alaska_get_refcount(b), 0ul);
  memset(w, 0, 4 * sizeof(void *));
  alaska_hfree(parent);
  alaska_dec_refcount(a);
  alaska_hfree(a);
  alaska_hfree(b);
}

TEST(Refcount, DecChildrenOfARawObject) {
  // A raw (huge) object is never counted itself, but the handles it holds are.
  void *a = alaska_halloc(16);
  void *raw = alaska_halloc(8192);
  alaska_inc_refcount(a);
  ((void **)raw)[100] = a;
  alaska_hfree(raw);  // raw objects are not queued
  EXPECT_EQ(alaska_get_refcount(a), 0ul);
  alaska_hfree(a);
}

TEST(Refcount, RecycledRawObjectIsZero) {
  // dec-on-free scans a raw object too: one handed out again must not hold the
  // last owner's words. (Dev's huge allocator gives fresh or MADV_DONTNEED'd pages.)
  constexpr size_t size = 8192;
  void *p = alaska_halloc(size);
  void **w = (void **)p;
  size_t n = alaska_usable_size(p) / sizeof(void *);
  for (size_t k = 0; k < n; k++) w[k] = (void *)0x8000000200000000UL;  // looks like a handle
  alaska_hfree(p);
  void *q = alaska_halloc(size);
  EXPECT_EQ(q, p);  // the same run, recycled
  w = (void **)q;
  size_t dirty = 0;
  for (size_t k = 0; k < alaska_usable_size(q) / sizeof(void *); k++)
    if (w[k] != nullptr) dirty++;
  EXPECT_EQ(dirty, 0ul);
  alaska_hfree(q);
}

TEST(Refcount, DeferredFreeDecsChildrenAtTheDrain) {
  // The periodic barrier drains every queue too: retry if it got in between.
  bool queued = false;
  for (int attempt = 0; attempt < 5 && !queued; attempt++) {
    void *a = alaska_halloc(16);
    void *parent = alaska_halloc(2 * sizeof(void *));
    alaska_inc_refcount(a);
    words_of(parent)[1] = a;
    alaska_hfree(parent);
    queued = alaska_get_refcount(a) == 1;  // queued, not yet dropped
    ASSERT_TRUE(drain_deferred_frees());
    EXPECT_EQ(alaska_get_refcount(a), 0ul);
    alaska_hfree(a);
  }
  EXPECT_TRUE(queued);
}

TEST(Refcount, IncHandlesInRangeAfterCopy) {
  void *a = alaska_halloc(16), *b = alaska_halloc(16);
  void *src = alaska_halloc(4 * sizeof(void *));
  void *dst = alaska_halloc(4 * sizeof(void *));
  void **s = words_of(src);
  s[0] = a; s[1] = b; s[2] = (void *)(~0UL); s[3] = a;
  memcpy(words_of(dst), s, 4 * sizeof(void *));
  alaska_inc_handles_in_range(words_of(dst), 4 * sizeof(void *));
  EXPECT_EQ(alaska_get_refcount(a), 2ul);
  EXPECT_EQ(alaska_get_refcount(b), 1ul);
  alaska_hfree_dec_children(dst);
  EXPECT_EQ(alaska_get_refcount(a), 0ul);
  EXPECT_EQ(alaska_get_refcount(b), 0ul);
  memset(words_of(dst), 0, 4 * sizeof(void *));
  memset(s, 0, 4 * sizeof(void *));
  alaska_hfree(dst); alaska_hfree(src);
  alaska_hfree(a); alaska_hfree(b);
}

TEST(Refcount, SurvivesAMovingRealloc) {
  void *h = alaska_halloc(16);
  void *old = alaska_translate(h);
  alaska_inc_refcount(h); alaska_inc_refcount(h); alaska_inc_refcount(h);
  void *r = alaska_hrealloc(h, 2000);
  ASSERT_EQ(r, h);
  EXPECT_NE(alaska_translate(h), old);
  EXPECT_EQ(alaska_get_refcount(h), 3ul);
  r = alaska_hrealloc(h, 24);
  ASSERT_EQ(r, h);
  EXPECT_EQ(alaska_get_refcount(h), 3ul);
  alaska_dec_refcount(h); alaska_dec_refcount(h); alaska_dec_refcount(h);
  alaska_hfree(h);
}

// A parent queued for deferred dec-on-free recorded h; h then grows into a huge
// object. The parent's dec, replayed at the drain, must not land on whatever
// handle got h's slot meanwhile.
TEST(Refcount, ReallocIntoHugeKeepsTheSlotUntilTheDrain) {
  void *h = alaska_halloc(32);
  void *parent = alaska_halloc(32);
  words_of(parent)[0] = h;
  alaska_inc_refcount(h);
  alaska_hfree(parent);  // queued, its dec of h recorded
  void *big = alaska_hrealloc(h, 8192);
  ASSERT_FALSE(alaska_is_handle(big));
  std::vector<void *> fresh;
  for (int i = 0; i < 64; i++) {
    void *k = alaska_halloc(32);
    alaska_inc_refcount(k);
    fresh.push_back(k);
  }
  alaska_refcount_reclaim();  // drains every queue
  for (void *k : fresh) {
    EXPECT_EQ(alaska_get_refcount(k), 1ul) << (k == h ? "h's slot" : "");
    alaska_dec_refcount(k);
    alaska_hfree(k);
  }
  alaska_hfree(big);
}

// A parent this thread queued recorded c; another thread frees c and fills its
// own queue, whose drain (backpressure, outside a barrier) frees c while the
// recorded dec is still queued here. A handle that gets c's slot must not take
// that dec when this thread's queue drains.
TEST(Refcount, AnotherThreadsDrainDoesNotHandOutASlotThisQueueStillDecs) {
  std::atomic<void *> child{nullptr};
  std::atomic<int> step{0};
  std::atomic<void *> reused{nullptr};
  std::atomic<bool> was_counted{false};
  std::thread t2([&] {
    void *c = alaska_halloc(8);  // its slot goes back to this thread's list
    child = c;
    step = 1;
    while (step.load() != 2) std::this_thread::yield();
    was_counted = alaska_get_refcount(c) == 1;  // the parent's dec still queued
    std::vector<void *> filler;
    for (int i = 0; i < 8191; i++) filler.push_back(alaska_halloc(8));
    alaska_hfree(c);
    for (void *f : filler) alaska_hfree(f);  // the 8192nd queued: drained here
    std::vector<void *> fresh;
    for (int k = 0; k < 3 * 8192 && reused.load() == nullptr; k++) {
      void *n = alaska_halloc(8);
      if (n == c) {
        alaska_inc_refcount(n);
        reused = n;
      } else {
        fresh.push_back(n);
      }
    }
    for (void *n : fresh) alaska_hfree(n);
  });
  while (step.load() != 1) std::this_thread::yield();
  void *c = child;
  void *parent = alaska_halloc(8);
  words_of(parent)[0] = c;
  alaska_inc_refcount(c);
  alaska_hfree(parent);  // queued here, its dec of c recorded
  step = 2;
  t2.join();
  alaska_refcount_reclaim();  // drains this thread's queue
  void *n = reused;
  if (n != nullptr) {
    EXPECT_EQ(alaska_get_refcount(n), 1ul) << "the parent's dec landed on c's new owner";
    alaska_dec_refcount(n);
    alaska_hfree(n);
  }
  if (!was_counted) {
    GTEST_SKIP() << "the periodic barrier drained the parent first";
  }
}

TEST(Refcount, MovedReallocZeroesTheNewTail) {
  // A word past the copy must not be a stale handle for dec-on-free to drop.
  void *h = alaska_halloc(16);
  void *r = alaska_hrealloc(h, 512);
  ASSERT_EQ(r, h);
  size_t n = alaska_usable_size(h) / sizeof(void *);
  void **w = words_of(h);
  for (size_t i = 2; i < n; i++) EXPECT_EQ(w[i], nullptr);
  alaska_hfree(h);
}

TEST(Refcount, NewObjectIsZeroToItsSlotEnd) {
  void *h = alaska_halloc(24);
  size_t n = alaska_usable_size(h) / sizeof(void *);
  void **w = words_of(h);
  for (size_t i = 0; i < n; i++) EXPECT_EQ(w[i], nullptr);
  alaska_hfree(h);
}

TEST(Refcount, ReallocOfNullIsZeroToItsSlotEnd) {
  // realloc(NULL, n) is malloc(n): a recycled slot must come back zeroed.
  constexpr int n = 64;
  void *stale = (void *)0x4141414141414141UL;
  void *objs[n];
  for (int i = 0; i < n; i++) {
    objs[i] = alaska_halloc(32);
    void **w = words_of(objs[i]);
    for (size_t k = 0; k < alaska_usable_size(objs[i]) / sizeof(void *); k++) w[k] = stale;
  }
  for (int i = 0; i < n; i++) alaska_hfree(objs[i]);
  ASSERT_TRUE(drain_deferred_frees());
  int dirty = 0;
  for (int i = 0; i < n; i++) {
    objs[i] = alaska_hrealloc(nullptr, 32);
    void **w = words_of(objs[i]);
    for (size_t k = 0; k < alaska_usable_size(objs[i]) / sizeof(void *); k++)
      if (w[k] != nullptr) dirty++;
  }
  EXPECT_EQ(dirty, 0);
  for (int i = 0; i < n; i++) alaska_hfree(objs[i]);
}

TEST(Refcount, RecycledSlotStartsAtZero) {
  constexpr int n = 64;
  void *old[n];
  for (int i = 0; i < n; i++) {
    old[i] = alaska_halloc(32);
    alaska_inc_refcount(old[i]);
    alaska_pin(old[i]);
  }
  for (int i = 0; i < n; i++) alaska_hfree(old[i]);
  ASSERT_TRUE(drain_deferred_frees());
  alaska_refcount_reclaim();  // a drain outside a barrier keeps the slots to it
  // The drain recycled every queued slot; allocate until the old ones come back.
  int reused = 0;
  std::vector<void *> fresh;
  for (int k = 0; k < 4 * 8192 && reused < n; k++) {
    void *h = alaska_halloc(32);
    fresh.push_back(h);
    EXPECT_EQ(alaska_get_refcount(h), 0ul);
    EXPECT_EQ(alaska_is_pinned(h), 0);
    for (int j = 0; j < n; j++)
      if (h == old[j]) reused++;
  }
  EXPECT_EQ(reused, n);
  for (void *h : fresh) alaska_hfree(h);
}

#endif
