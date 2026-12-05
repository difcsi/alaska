#include <gtest/gtest.h>
#include <alaska.h>
#include <alaska/core/Runtime.hpp>



class LiveHandleTest : public ::testing::Test {
 public:
  void SetUp() override { tc = rt.new_threadcache(); }
  void TearDown() override { rt.del_threadcache(tc); }

  alaska::Runtime rt;
  alaska::ThreadCache *tc;
};

TEST_F(LiveHandleTest, AllocatedHandleIsLive) {
  void *h = tc->halloc(32);
  EXPECT_TRUE(rt.handle_table.is_live_handle(alaska::Mapping::from_handle(h)));
  tc->hfree(h);
}

TEST_F(LiveHandleTest, FreedHandleIsNotLive) {
  void *h = tc->halloc(32);
  auto *m = alaska::Mapping::from_handle(h);
  tc->hfree(h, /*allow_reuse=*/false);  // freed now, not kept by the reuse cache
  EXPECT_FALSE(rt.handle_table.is_live_handle(m));
}

TEST_F(LiveHandleTest, NullMisalignedAndOutsideAreNotLive) {
  void *h = tc->halloc(32);
  auto *m = alaska::Mapping::from_handle(h);
  EXPECT_FALSE(rt.handle_table.is_live_handle(nullptr));
  EXPECT_FALSE(rt.handle_table.is_live_handle((alaska::Mapping *)((uintptr_t)m + 1)));
  int local = 0;
  EXPECT_FALSE(rt.handle_table.is_live_handle((alaska::Mapping *)&local));
  tc->hfree(h);
}

TEST_F(LiveHandleTest, BackingInsideTheTableIsNotLive) {
  // main-rc: the shape of a free-list link that kept its invl bit clear.
  void *h = tc->halloc(32);
  auto *m = alaska::Mapping::from_handle(h);
  void *data = m->get_pointer();
  m->set_pointer(rt.handle_table.get_base());
  EXPECT_FALSE(rt.handle_table.is_live_handle(m));
  m->set_pointer(data);
  EXPECT_TRUE(rt.handle_table.is_live_handle(m));
  tc->hfree(h);
}

TEST_F(LiveHandleTest, SlabHeaderSlotIsNotLive) {
  // Slot 0 of a slab holds its HandleSlab pointer; INT64_MIN decodes to slab 0's.
  void *h = tc->halloc(32);
  auto *slot0 = (alaska::Mapping *)rt.handle_table.get_base();
  EXPECT_FALSE(rt.handle_table.is_live_handle(slot0));
  EXPECT_EQ(alaska::Mapping::from_handle((void *)0x8000000000000000UL), slot0);
  tc->hfree(h);
}

// liballocs' trailing insert sits in the last word of an object, which dec-on-free
// and the cycle collector scan. As liballocs seeds it -- a lifetime-policy mask in
// the top four bits, the rest zero -- it never reads as a live handle, whichever
// policies are attached.
TEST_F(LiveHandleTest, LiballocsInsertIsNotLive) {
  void *h = tc->halloc(32);
  for (uint64_t policies = 0; policies < 16; policies++) {
    void *word = (void *)(policies << 60);
    EXPECT_FALSE(rt.handle_table.is_live_handle(alaska::Mapping::from_handle_safe(word)))
        << policies;
  }
  tc->hfree(h);
}
