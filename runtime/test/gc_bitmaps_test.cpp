#include <gtest/gtest.h>
#include <alaska.h>
#include <alaska/core/Runtime.hpp>
#include <alaska/handles/gc_bitmaps.hpp>

// The core defines these in every build; alaska.h declares them only where
// libalaska exports them (ALASKA_ENABLE_REFCOUNT).
extern "C" {
void alaska_gc_present_clear(void);
void alaska_gc_present_mark(void *handle);
int alaska_gc_present_test(void *handle);
}



class GcBitmapsTest : public ::testing::Test {
 public:
  void SetUp() override { tc = rt.new_threadcache(); }
  void TearDown() override { rt.del_threadcache(tc); }

  alaska::Runtime rt;
  alaska::ThreadCache *tc;
};

TEST_F(GcBitmapsTest, MarkedHandleIsPresentUntilCleared) {
  void *h = tc->halloc(32);
  alaska_gc_present_clear();
  alaska_gc_present_mark(h);
  EXPECT_EQ(alaska_gc_present_test(h), 1);
  alaska_gc_present_clear();
  EXPECT_EQ(alaska_gc_present_test(h), 0);
  tc->hfree(h);
}

TEST_F(GcBitmapsTest, UnmarkedHandleIsAbsent) {
  void *a = tc->halloc(32);
  void *b = tc->halloc(32);
  alaska_gc_present_clear();
  alaska_gc_present_mark(a);
  EXPECT_EQ(alaska_gc_present_test(a), 1);
  EXPECT_EQ(alaska_gc_present_test(b), 0);
  tc->hfree(a);
  tc->hfree(b);
}

TEST_F(GcBitmapsTest, NonHandleIsConservativelyPresent) {
  // main-rc: the collector never frees what it cannot represent.
  int local = 0;
  alaska_gc_present_clear();
  alaska_gc_present_mark(&local);  // no-op
  EXPECT_EQ(alaska_gc_present_test(&local), 1);
  EXPECT_EQ(alaska_gc_present_test(nullptr), 1);
}

TEST_F(GcBitmapsTest, NullcountSetCollectClear) {
  void *h = tc->halloc(32);
  auto *m = alaska::Mapping::from_handle(h);
  size_t before = alaska::gc::nullcount_bm_count();
  alaska::gc::nullcount_bm_set(m);
  EXPECT_EQ(alaska::gc::nullcount_bm_count(), before + 1);
  ck::vec<alaska::Mapping *> out;
  alaska::gc::nullcount_bm_collect(out);
  bool found = false;
  for (auto *x : out)
    if (x == m) found = true;
  EXPECT_TRUE(found);
  alaska::gc::nullcount_bm_clear(m);
  EXPECT_EQ(alaska::gc::nullcount_bm_count(), before);
  tc->hfree(h);
}
