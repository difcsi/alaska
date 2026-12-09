// The exact size a sized object was asked for, kept in its page's metadata (the slot
// and size_of() stay on the 16-byte-aligned size) and carried wherever the object moves.

#include <gtest/gtest.h>
#include <alaska/ThreadCache.hpp>
#include <alaska/Runtime.hpp>
#include <alaska/alaska.hpp>

extern "C" unsigned long alaska_object_requested_size(void *backing);

class ExactSizeTest : public ::testing::Test {
 public:
  void SetUp() override { tc = rt.new_threadcache(); }
  void TearDown() override { rt.del_threadcache(tc); }

  void free_now(void *h) {
    tc->hfree(h);
#if ALASKA_ENABLE_REFCOUNT
    tc->flush_reuse_cache();
#endif
  }

  unsigned long req_of(void *h) {
    return alaska_object_requested_size(alaska::Mapping::translate(h));
  }

  alaska::Runtime rt;
  alaska::ThreadCache *tc;
};

static const size_t sizes[] = {0, 1, 15, 16, 17, 100, 4095, 4096, 65000};


TEST_F(ExactSizeTest, exact_size_classes) {
  for (size_t req : sizes) {
    SCOPED_TRACE(req);
    void *h = tc->halloc(req);
    ASSERT_NE(h, nullptr);
    EXPECT_EQ(req_of(h), req);

    // A filler of the new size first, so compaction has a lower slot to move h into.
    void *f = tc->halloc(req + 3);
    h = tc->hrealloc(h, req + 3);
    ASSERT_NE(h, nullptr);
    EXPECT_EQ(req_of(h), req + 3);

    void *before = alaska::Mapping::translate(h);
    free_now(f);
    rt.heap.compact_sizedpages();
    EXPECT_NE(alaska::Mapping::translate(h), before);
    EXPECT_EQ(req_of(h), req + 3);

    free_now(h);
  }
}


// Two objects of one class (with or without the reserve) and different pads swap slots.
TEST_F(ExactSizeTest, jumble_swaps_sizes) {
  void *a = tc->halloc(17);
  void *b = tc->halloc(20);
  void *pa = alaska::Mapping::translate(a);
  rt.heap.jumble();
  EXPECT_EQ(alaska::Mapping::translate(b), pa);
  EXPECT_EQ(req_of(a), 17);
  EXPECT_EQ(req_of(b), 20);
  free_now(a);
  free_now(b);
}


// Reusing a stashed slot records the new request.
TEST_F(ExactSizeTest, reuse_records_new_size) {
  void *a = tc->halloc(40);
  tc->hfree(a);
  void *b = tc->halloc(33);
  EXPECT_EQ(req_of(b), 33);
  free_now(b);
}


// Moving into a locality page keeps the requested size.
TEST_F(ExactSizeTest, localize_keeps_size) {
  for (size_t req : {1, 15, 100, 500}) {
    SCOPED_TRACE(req);
    void *h = tc->halloc(req);
    void *before = alaska::Mapping::translate(h);
    ASSERT_TRUE(tc->localize(h, 100));
    EXPECT_NE(alaska::Mapping::translate(h), before);
    EXPECT_EQ(req_of(h), req);
  }
}


TEST_F(ExactSizeTest, huge_and_foreign) {
  void *h = tc->halloc(100000);
  EXPECT_EQ(alaska_object_requested_size(h), 100000);
  int x;
  EXPECT_EQ(alaska_object_requested_size(&x), 0);
  tc->hfree(h);
}
