#include <gtest/gtest.h>
#include <alaska.h>
#include <alaska/alaska.hpp>
#include <alaska/core/Runtime.hpp>
#include <alaska/core/ThreadCache.hpp>
#include <stdlib.h>


TEST(Mapping, PointerAndRefcountDoNotDisturbEachOther) {
  alaska::Mapping m{}; void *p = (void *)0x7f12345678f0;
  m.set_pointer(p);
  for (int i = 0; i < 5; i++) m.inc_refcount();
  EXPECT_EQ(m.get_pointer(), p); EXPECT_EQ(m.get_refcount(), 5u);
  m.set_pinned(true); m.set_pointer((void *)0x1000);
  EXPECT_TRUE(m.is_pinned()); EXPECT_EQ(m.get_refcount(), 5u);
}

TEST(Mapping, LayoutIsMainRcs) {
  EXPECT_EQ(alaska::Mapping::kRefcountShift, 47u);
  EXPECT_EQ(alaska::Mapping::kPinnedBit, 1ULL << 61);
  EXPECT_EQ(alaska::Mapping::kOnNullcountBit, 1ULL << 63);
}

TEST(Mapping, RefcountWrapsAndDecrements) {
  alaska::Mapping m{}; void *p = (void *)0x7f12345678f0;
  m.set_pointer(p);
  EXPECT_EQ(m.dec_refcount(), (int)alaska::Mapping::kRefcountMaxField);
  EXPECT_EQ(m.inc_refcount(), 0);
  EXPECT_EQ(m.add_refcount(3), 3);
  EXPECT_EQ(m.dec_refcount(), 2);
  EXPECT_EQ(m.get_pointer(), p); EXPECT_FALSE(m.is_pinned()); EXPECT_FALSE(m.is_free());
}

TEST(Mapping, NullcountHintIsItsOwnBit) {
  alaska::Mapping m{}; void *p = (void *)0x7f12345678f0;
  m.set_pointer(p); m.inc_refcount();
  m.set_on_nullcount(true);
  EXPECT_TRUE(m.is_on_nullcount());
  EXPECT_EQ(m.get_pointer(), p); EXPECT_EQ(m.get_refcount(), 1u); EXPECT_FALSE(m.is_free());
  m.set_on_nullcount(false);
  EXPECT_FALSE(m.is_on_nullcount());
  EXPECT_EQ(m.get_raw_value(), (uint64_t)p | (1ULL << alaska::Mapping::kRefcountShift));
}

TEST(Mapping, FreeListLinkSetsInvlAndClearsTheRest) {
  alaska::Mapping m{}, n{};
  m.set_pointer((void *)0x7f12345678f0);
  m.inc_refcount(); m.set_pinned(true); m.set_on_nullcount(true);
  EXPECT_EQ(m.get_next(), nullptr);  // not free
  m.set_next(&n);
  EXPECT_TRUE(m.is_free()); EXPECT_EQ(m.get_next(), &n);
  EXPECT_EQ(m.get_refcount(), 0u); EXPECT_FALSE(m.is_pinned()); EXPECT_FALSE(m.is_on_nullcount());
  m.set_next(nullptr);
  EXPECT_TRUE(m.is_free()); EXPECT_EQ(m.get_next(), nullptr);
  m.set_pointer((void *)0x1000);
  EXPECT_FALSE(m.is_free()); EXPECT_EQ(m.get_pointer(), (void *)0x1000);
  m.reset();
  EXPECT_EQ(m.get_raw_value(), 0u); EXPECT_FALSE(m.is_free());
}

TEST(Mapping, NonHandlesDecodeToNothing) {
  // alaska_pin/unpin/is_pinned do nothing on these: from_handle_safe gives null.
  int local = 0;
  EXPECT_EQ(alaska::Mapping::from_handle_safe(nullptr), nullptr);
  EXPECT_EQ(alaska::Mapping::from_handle_safe(&local), nullptr);
  void *raw = malloc(16);
  EXPECT_EQ(alaska::Mapping::from_handle_safe(raw), nullptr);
  free(raw);
}



class MappingTableTest : public ::testing::Test {
 public:
  void SetUp() override { tc = rt.new_threadcache(); }
  void TearDown() override { rt.del_threadcache(tc); }

  alaska::Runtime rt;
  alaska::ThreadCache *tc;
};

TEST_F(MappingTableTest, FreedMappingIsOnTheFreeList) {
  void *h = tc->halloc(32);
  auto *m = alaska::Mapping::from_handle(h);
  EXPECT_FALSE(m->is_free());
  EXPECT_TRUE(rt.handle_table.valid_handle(m));
  tc->hfree(h, /*allow_reuse=*/false);  // freed now, not kept by the reuse cache
  EXPECT_TRUE(m->is_free());
  EXPECT_FALSE(rt.handle_table.valid_handle(m));
}

TEST_F(MappingTableTest, ReusedMappingStartsClean) {
  void *h = tc->halloc(32);
  auto *m = alaska::Mapping::from_handle(h);
  m->inc_refcount(); m->inc_refcount(); m->set_pinned(true);
  tc->hfree(h);
  void *h2 = tc->halloc(32);
  ASSERT_EQ(alaska::Mapping::from_handle(h2), m);  // the slab's free list is LIFO
  EXPECT_FALSE(m->is_free()); EXPECT_FALSE(m->is_pinned());
  EXPECT_EQ(m->get_refcount(), 0u);
  tc->hfree(h2);
}

TEST_F(MappingTableTest, ValidHandleRejectsMisalignedMappings) {
  void *h = tc->halloc(32);
  auto *m = alaska::Mapping::from_handle(h);
  EXPECT_TRUE(rt.handle_table.valid_handle(m));
  EXPECT_FALSE(rt.handle_table.valid_handle((alaska::Mapping *)((uintptr_t)m + 4)));
  tc->hfree(h);
}

TEST_F(MappingTableTest, ForEachHandleVisitsOnlyLiveMappings) {
  void *a = tc->halloc(32), *b = tc->halloc(32), *c = tc->halloc(32);
  tc->hfree(b, /*allow_reuse=*/false);  // freed now, not kept by the reuse cache
  int n = 0, seen_b = 0;
  rt.handle_table.for_each_handle([&](alaska::Mapping *m) {
    n++;
    if (m == alaska::Mapping::from_handle(b)) seen_b++;
  });
  EXPECT_EQ(n, 2); EXPECT_EQ(seen_b, 0);
  tc->hfree(a); tc->hfree(c);
}

TEST_F(MappingTableTest, CheckMappingSkipsNeverAllocatedMappings) {
  void *h = tc->halloc(32);
  auto *m = alaska::Mapping::from_handle(h);
  alaska::Mapping *out_m = nullptr; void *out_data = nullptr;
  EXPECT_TRUE(alaska::check_mapping(h, out_m, out_data));
  EXPECT_EQ(out_m, m);
  auto *never = m + 4096;  // past the slab's bump-extended mappings: all zero
  ASSERT_EQ(never->get_raw_value(), 0u);
  EXPECT_FALSE(alaska::check_mapping(never->to_handle(0), out_m, out_data));
  tc->hfree(h);
}
