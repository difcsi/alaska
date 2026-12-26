// The exact size a sized object was asked for, kept in its page's metadata (the slot
// and size_of() stay on the 16-byte-aligned size) and carried wherever the object moves.

#include <gtest/gtest.h>
#include <alaska/ThreadCache.hpp>
#include <alaska/Runtime.hpp>
#include <alaska/alaska.hpp>
#include <map>
#include <utility>

// The liballocs trailer reserve, as in core/ThreadCache.cpp.
#ifndef ALASKA_LIBALLOCS_INSERT_RESERVE
#define ALASKA_LIBALLOCS_INSERT_RESERVE 0
#endif

extern "C" void *alaska_object_base(void *backing);
extern "C" void *alaska_handle_for(void *backing);
extern "C" unsigned long alaska_object_size(void *backing);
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

  // Ask about every word of the page `in` is in: those of `live`'s objects (handle -> request)
  // must get the object, all others, headers and tail included, none. Returns how many were none.
  size_t ask_whole_page(void *in, const std::map<void *, size_t> &live) {
    auto *page = rt.heap.pt.get_unaligned(in);
    std::map<char *, std::pair<void *, size_t>> at;  // base -> handle, request
    for (auto [h, req] : live) {
      char *base = (char *)alaska::Mapping::translate(h);
      if (page->contains(base)) at[base] = {h, req};
    }
    size_t none = 0;
    for (char *p = (char *)page->start(); p < (char *)page->end(); p += 8) {
      auto it = at.upper_bound(p);
      char *base = it == at.begin() ? nullptr : (--it)->first;
      if (base && p >= base + page->size_of(base)) base = nullptr;
      void *handle = base ? (char *)it->second.first + (p - base) : nullptr;
      if (alaska_object_base(p) != base || alaska_handle_for(p) != handle ||
          alaska_object_size(p) != (base ? page->size_of(base) : 0) ||
          alaska_object_requested_size(p) != (base ? it->second.second : 0)) {
        ADD_FAILURE() << "wrong answer " << p - (char *)page->start() << " bytes into the page: base "
                      << alaska_object_base(p) << ", want " << (void *)base;
        return none;
      }
      none += base == nullptr;
    }
    return none;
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


// Any address in a sized page: its headers, free slots and the tail past the last slot hold no
// object, whatever the first object's bytes, which follow the last header, look like.
TEST_F(ExactSizeTest, any_address_in_sized_page) {
  for (size_t size : {16, 100, 1000, 5000}) {
    // A request that fills its slot.
    size_t req = alaska::class_to_size(alaska::size_to_class(size)) - ALASKA_LIBALLOCS_INSERT_RESERVE;
    SCOPED_TRACE(req);
    std::map<void *, size_t> live;
    void *first = tc->halloc(req);
    auto *page = rt.heap.pt.get_unaligned(alaska::Mapping::translate(first));
    // Fill the page, so its last slot is taken too.
    for (void *h = first; page->contains(alaska::Mapping::translate(h)); h = tc->halloc(req)) {
      memset(alaska::Mapping::translate(h), 0x41, req);
      live[h] = req;
    }
    void *in = alaska::Mapping::translate(first);
    EXPECT_GT(ask_whole_page(in, live), 0);

    int i = 0;
    for (auto it = live.begin(); it != live.end();) {
      if (i++ % 3) {
        free_now(it->first);
        it = live.erase(it);
      } else
        ++it;
    }
    EXPECT_GT(ask_whole_page(in, live), 0);
  }
}


// And in a locality page, whose metadata grows down from its end.
TEST_F(ExactSizeTest, any_address_in_locality_page) {
  std::map<void *, size_t> live;
  void *h = nullptr;
  for (size_t req : {1, 15, 100, 500, 17, 300}) {
    h = tc->halloc(req);
    ASSERT_TRUE(tc->localize(h, 100));
    live[h] = req;
  }
  void *in = alaska::Mapping::translate(h);
  EXPECT_GT(ask_whole_page(in, live), 0);

  free_now(live.begin()->first);
  live.erase(live.begin());
  EXPECT_GT(ask_whole_page(in, live), 0);
}
