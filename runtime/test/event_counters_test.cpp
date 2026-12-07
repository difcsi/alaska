#include <gtest/gtest.h>
#include <alaska.h>
#include <alaska/core/Runtime.hpp>
#if ALASKA_ENABLE_EVENT_COUNTERS
#include <alaska/core/EventCounters.hpp>
#include <stdio.h>
#include <string.h>
#endif



class CensusTest : public ::testing::Test {
 public:
  void SetUp() override { tc = rt.new_threadcache(); }
  void TearDown() override { rt.del_threadcache(tc); }

  alaska::Runtime rt;
  alaska::ThreadCache *tc;
};

TEST_F(CensusTest, CountsLiveHandlesOnly) {
  auto c0 = rt.handle_table.census_handles();
  void *a = tc->halloc(32);
  void *b = tc->halloc(64);
  void *c = tc->halloc(128);
  tc->hfree(b, /*allow_reuse=*/false);  // freed now, not kept by the reuse cache
  auto c1 = rt.handle_table.census_handles();
  EXPECT_EQ(c1.total, c0.total + 2);
  EXPECT_EQ(c1.nonzero_refcount, 0u);
  tc->hfree(a, false);
  tc->hfree(c, false);
  EXPECT_EQ(rt.handle_table.census_handles().total, c0.total);
}



#if ALASKA_ENABLE_EVENT_COUNTERS
using namespace alaska::events;

static uint64_t load(uint64_t &c) { return __atomic_load_n(&c, __ATOMIC_RELAXED); }

TEST_F(CensusTest, MidSizeAllocsAreTheFormerHandles) {
  uint64_t m0 = load(g_mid_size_allocs);
  void *p[4] = {tc->halloc(4095), tc->halloc(4096), tc->halloc(65535), tc->halloc(65536)};
  EXPECT_EQ(load(g_mid_size_allocs), m0 + 2);
  for (auto *x : p)
    tc->hfree(x);
}

TEST_F(CensusTest, ReallocGrowthIntoMidSizeCounts) {
  void *h = tc->halloc(16);
  uint64_t m0 = load(g_mid_size_allocs);
  h = tc->hrealloc(h, 8192);
  EXPECT_EQ(load(g_mid_size_allocs), m0 + 1);
  tc->hfree(h);
}

TEST_F(CensusTest, AlignedMidSizeAllocsCount) {
  uint64_t m0 = load(g_mid_size_allocs);
  void *a = tc->halloc_aligned(16, 4096);
  void *b = tc->halloc_aligned(64, 100);
  EXPECT_EQ(load(g_mid_size_allocs), m0 + 1);
  tc->hfree(a);
  tc->hfree(b);
}

static void halloc_hfree_in_child(void) {
  uint64_t a0 = load(g_halloc_count), f0 = load(g_hfree_count);
  void *a = alaska::halloc(32), *b = alaska::hcalloc(2, 32), *c = alaska::halloc(70000);
  alaska::hfree(a);
  alaska::hfree(b);
  alaska::hfree(c);
  alaska::hfree(nullptr);
  bool ok = load(g_halloc_count) == a0 + 3 && load(g_hfree_count) == f0 + 3;
  _exit(ok ? 0 : 1);
}

TEST(EventCounters, HallocAndHfreeAreCounted) {
  // In a child: alaska::halloc boots the process-wide runtime.
  EXPECT_EXIT(halloc_hfree_in_child(), ::testing::ExitedWithCode(0), "");
}

TEST_F(CensusTest, DumpWritesKeyValueLines) {
  char path[] = "/tmp/alaska_events_XXXXXX";
  int fd = mkstemp(path);
  ASSERT_GE(fd, 0);
  close(fd);
  void *h = tc->halloc(32);
  setenv("ALASKA_EVENT_LOG", path, 1);
  alaska_events_dump();
  unsetenv("ALASKA_EVENT_LOG");
  tc->hfree(h);

  FILE *f = fopen(path, "r");
  ASSERT_NE(f, nullptr);
  char line[128];
  int seen = 0;
  unsigned long total = 0;
  const char *keys[] = {"halloc=", "hfree=", "mid_size_allocs=", "incref=", "decref=",
      "gc_frees=", "compactions=", "objects_moved=", "handles_total=", "handles_nonzero_rc=",
      "rc_deferred=", "rc_applied=", "rc_coalesced=", "rc_overflow=", "rc_self_flushes=",
      "rc_log_hwm="};
  while (fgets(line, sizeof(line), f)) {
    ASSERT_NE(strchr(line, '='), nullptr) << line;
    for (auto *k : keys)
      if (strncmp(line, k, strlen(k)) == 0) seen++;
    sscanf(line, "handles_total=%lu", &total);
  }
  fclose(f);
  unlink(path);
  EXPECT_EQ(seen, 16);
  EXPECT_GE(total, 1u);
}
#endif
