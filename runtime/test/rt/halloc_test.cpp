#include <gtest/gtest.h>
#include <alaska.h>

// libalaska's C API, through the runtime its constructor sets up.

TEST(RtHalloc, SmallIsAHandle) {
  void *h = alaska_halloc(32);
  ASSERT_NE(h, nullptr);
  EXPECT_LT((intptr_t)h, 0);
  EXPECT_GE(alaska_usable_size(h), 32ul);
  alaska_hfree(h);
}

TEST(RtHalloc, LargeIsRaw) {
  void *p = alaska_halloc(8192);
  ASSERT_NE(p, nullptr);
  EXPECT_GT((intptr_t)p, 0);
  alaska_hfree(p);
}
