#include <gtest/gtest.h>
#include <alaska.h>
#include "alaska/Configuration.hpp"
#include "alaska/util/Logger.hpp"
#include "alaska/heaps/SizeClass.hpp"
#include "gtest/gtest.h"
#include <vector>
#include <alaska/heaps/Heap.hpp>

#include <alaska/core/Runtime.hpp>


static alaska::Configuration g_config;
class HeapTest : public ::testing::Test {
 public:
  void SetUp() override {
    // Make it so we only get warnings
    alaska::set_log_level(LOG_WARN);
  }
  void TearDown() override {}

  alaska::Heap heap{g_config};
};


TEST_F(HeapTest, HeapSanity) {
  // This test is just to make sure that the heap is correctly initialized.
}




TEST_F(HeapTest, SizedPageGet) {
  auto sp = heap.get_sizedpage(16);
  ASSERT_NE(sp, nullptr);
}




// Objects allocated in a sized page, every other one freed, some pinned: one
// compaction slides the rest down. Each handle still reaches its own contents, a
// pinned one has not moved, and the page then hands out only free slots.
TEST_F(HeapTest, CompactionMovesAndKeepsData) {
  alaska::Runtime rt;  // for its handle table: the pages come from `heap`
  auto *hs = rt.handle_table.fresh_slab();
  auto *sp = heap.get_sizedpage(16);
  ASSERT_NE(sp, nullptr);

  constexpr int n = 1000;
  std::vector<alaska::Mapping *> ms(n, nullptr);
  std::vector<void *> pinned_at(n, nullptr);
  auto fill = [](void *d, uint64_t i) {
    ((uint64_t *)d)[0] = i * 0x9E3779B97F4A7C15ull;
    ((uint64_t *)d)[1] = ~i;
  };
  auto intact = [](void *d, uint64_t i) {
    return ((uint64_t *)d)[0] == i * 0x9E3779B97F4A7C15ull && ((uint64_t *)d)[1] == ~i;
  };
  for (int i = 0; i < n; i++) {
    auto *m = hs->alloc();
    ASSERT_NE(m, nullptr);
    void *d = sp->alloc(*m, 16);
    ASSERT_NE(d, nullptr);
    m->set_pointer(d);
    fill(d, i);
    ms[i] = m;
  }
  for (int i = 1; i < n; i += 2) {
    sp->release_local(*ms[i], ms[i]->get_pointer());
    hs->free(ms[i]);
    ms[i] = nullptr;
  }
  for (int i = 600; i < n; i += 100) {
    ms[i]->set_pinned(true);
    pinned_at[i] = ms[i]->get_pointer();
  }

  EXPECT_GT(heap.compact_sizedpages(), 0);
  // Every hole below a movable object was filled.
  EXPECT_EQ(heap.compact_sizedpages(), 0);

  for (int i = 0; i < n; i += 2) {
    ASSERT_FALSE(ms[i]->is_free());
    EXPECT_TRUE(intact(ms[i]->get_pointer(), i)) << i;
    EXPECT_EQ(sp->mapping_of(ms[i]->get_pointer()), ms[i]) << i;
    if (pinned_at[i]) {
      EXPECT_EQ(ms[i]->get_pointer(), pinned_at[i]) << i;
      EXPECT_TRUE(ms[i]->is_pinned()) << i;
    }
  }

  // The page hands out free slots only, until it is full.
  std::vector<alaska::Mapping *> fresh;
  while (true) {
    auto *m = hs->alloc();
    if (m == nullptr) break;
    void *d = sp->alloc(*m, 16);
    if (d == nullptr) {
      hs->free(m);
      break;
    }
    m->set_pointer(d);
    fill(d, n + fresh.size());
    fresh.push_back(m);
  }
  EXPECT_GE(fresh.size(), (size_t)n / 2);
  for (int i = 0; i < n; i += 2) EXPECT_TRUE(intact(ms[i]->get_pointer(), i)) << i;
  for (size_t j = 0; j < fresh.size(); j++)
    EXPECT_TRUE(intact(fresh[j]->get_pointer(), n + j)) << j;
}
