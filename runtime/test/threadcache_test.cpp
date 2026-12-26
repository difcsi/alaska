#include <gtest/gtest.h>
#include <alaska.h>
#include "alaska/HeapPage.hpp"
#include "alaska/Logger.hpp"
#include "gtest/gtest.h"
#include <vector>
#include <alaska/Heap.hpp>

#include <alaska/ThreadCache.hpp>
#include <alaska/Runtime.hpp>
#include <sys/mman.h>

class ThreadCacheTest : public ::testing::Test {
 public:
  void SetUp() override {
    t1 = rt.new_threadcache();
    t2 = rt.new_threadcache();
  }
  void TearDown() override {
    rt.del_threadcache(t1);
    rt.del_threadcache(t2);
  }


  // We need a runtime here to manage things like the heap, and the
  // construction and management of threadcaches.
  alaska::Runtime rt;

  // The tests each have two thread caches. Note we don't have two
  // threads in this test fixture, as thread caches are technically
  // not directly associated with threads in the core runtime.
  // Instead, we just have two thread caches which we treat as two
  // different threads logically
  alaska::ThreadCache *t1, *t2;
};



TEST_F(ThreadCacheTest, Sanity) {
  // This test is just to make sure that the runtime and thread caches
  // are initialized correctly.
}

TEST_F(ThreadCacheTest, Halloc) {
  void *h = t1->halloc(16);
  ASSERT_NE(h, nullptr);
}


// As malloc(0) from glibc: an object, and not the same one twice.
TEST_F(ThreadCacheTest, HallocZeroIsAnObject) {
  void *h1 = t1->halloc(0);
  void *h2 = t1->halloc(0);
  ASSERT_NE(h1, nullptr);
  ASSERT_NE(h2, nullptr);
  ASSERT_NE(h1, h2);
}

TEST_F(ThreadCacheTest, HallocUnique) {
  void *h1 = t1->halloc(16);
  void *h2 = t1->halloc(16);
  ASSERT_NE(h1, h2);
}

// A zeroed object is zero to the end of its slot, not just of the request: dec-on-free and the
// cycle collector read up to get_size(), and would take a stale handle there for a reference.
// Of the two freed slots, refcount builds hand one back from the reuse cache; the other comes
// from the page's free list.
TEST_F(ThreadCacheTest, HallocZeroesTheWholeSlot) {
  for (size_t size : {8, 24}) {
    void *h[2], *p[2];
    for (int i = 0; i < 2; i++) {
      h[i] = t1->halloc(size);
      p[i] = alaska::Mapping::translate(h[i]);
      memset(p[i], 0xAB, t1->get_size(h[i]));
    }
    for (void *x : h) t1->hfree(x);

    for (int i = 0; i < 2; i++) {
      h[i] = t1->halloc(size, /*zero=*/true);
      auto *q = (unsigned char *)alaska::Mapping::translate(h[i]);
      ASSERT_TRUE(q == p[0] || q == p[1]);  // a dirty slot
      for (size_t b = 0; b < t1->get_size(h[i]); b++)
        EXPECT_EQ(q[b], 0) << "halloc(" << size << ") #" << i << ", byte " << b;
    }
    for (void *x : h) t1->hfree(x);
  }
}


TEST_F(ThreadCacheTest, HallocFreeHallocLocal) {
  size_t size = 16;
  // Allocate one handle
  void *h1 = t1->halloc(size);
  // Translate it...
  void *p1 = alaska::Mapping::translate(h1);
  // Free it LOCALLY
  t1->hfree(h1);

  // Then allocate another handle. The threadcache should return the same backing memory
  void *h2 = t1->halloc(size);
  // Translate it to get the backing address
  void *p2 = alaska::Mapping::translate(h2);
  // The old (UAF) backing address should equal the new one.
  ASSERT_EQ(p1, p2);
  // And the handles should be the same... of course
  ASSERT_EQ(h1, h2);

  // NOTE: this test only makes sense in this controlled environment.
}



TEST_F(ThreadCacheTest, HallocFreeHallocRemote) {
  size_t size = 16;
  // Allocate one handle
  void *h1 = t1->halloc(size);
  // Translate it...
  void *p1 = alaska::Mapping::translate(h1);

  // Free it REMOTELY (on t2)
  t2->hfree(h1);

  // Then allocate another handle. The threadcache should return the same backing memory
  void *h2 = t1->halloc(size);
  // Translate it to get the backing address
  void *p2 = alaska::Mapping::translate(h2);

  // The old (UAF) backing address should not be the same because of the remote free.
  ASSERT_NE(p1, p2);
  // TODO: we currently don't care about handle equality here

  // NOTE: this test only makes sense in this controlled environment.
}




// Test that the thread cache can allocate 1M objects
TEST_F(ThreadCacheTest, Halloc1M) {
  size_t size = 64;
  for (int i = 0; i < 1 << 20; i++) {
    void *h = t1->halloc(size);
    ASSERT_NE(h, nullptr);
  }
}



// Test that the thread cache can allocate a large object
TEST_F(ThreadCacheTest, HallocHuge) {
  void *h = t1->halloc(1LU << 23);
  ASSERT_NE(h, nullptr);
}


// A size no object can have fails, as malloc's does; it is not handed out as the
// page-sized object its wrapped mapping size would give. A failed hrealloc leaves
// the old object as it was.
TEST_F(ThreadCacheTest, SizeThatWrapsFails) {
  void *h = t1->halloc(16);
  ASSERT_NE(h, nullptr);
  memset(alaska::Mapping::from_handle_safe(h)->get_pointer(), 0x5a, 16);
  for (size_t i = 0; i < 8; i++) {
    size_t size = SIZE_MAX - i * 512;
    EXPECT_EQ(t1->halloc(size), nullptr) << "halloc(SIZE_MAX - " << i * 512 << ")";
    EXPECT_EQ(t1->hrealloc(h, size), nullptr) << "hrealloc(h, SIZE_MAX - " << i * 512 << ")";
  }
  ASSERT_NE(alaska::Mapping::from_handle_safe(h), nullptr);
  EXPECT_EQ(((unsigned char *)alaska::Mapping::from_handle_safe(h)->get_pointer())[15], 0x5a);
}

// A few tests that validate that threadcache hrealloc works correctly and produces objects of the
// right size
TEST_F(ThreadCacheTest, Hrealloc) {
  void *h = t1->halloc(16);
  void *h2 = t1->hrealloc(h, 32);
  ASSERT_NE(h2, nullptr);
}

TEST_F(ThreadCacheTest, HreallocSize) {
  void *h = t1->halloc(16);
  // get_size() is the slot's, which holds the liballocs reserve too.
  void *h2 = t1->hrealloc(h, 32 - ALASKA_LIBALLOCS_INSERT_RESERVE);
  ASSERT_EQ(t1->get_size(h2), 32);
}

// malloc_usable_size: all of it is the program's, so not the reserve, where liballocs
// reads the object's type.
TEST_F(ThreadCacheTest, UsableSizeLeavesOutReserve) {
  for (size_t req : {1, 15, 16, 17, 100, 4095}) {
    SCOPED_TRACE(req);
    void *h = t1->halloc(req);
    size_t slot = t1->get_size(h), usable = t1->usable_size(h);
    EXPECT_GE(usable, req);
    EXPECT_EQ(usable, slot - ALASKA_LIBALLOCS_INSERT_RESERVE);
    char *p = (char *)alaska::Mapping::translate(h);
    memset(p + usable, 0x5a, slot - usable);
    memset(p, 0, usable);
    for (size_t i = usable; i < slot; i++)
      ASSERT_EQ(p[i], 0x5a);
    t1->hfree(h);
  }
  void *huge = t1->halloc(100000);
  EXPECT_EQ(t1->usable_size(huge), 100000u);
  t1->hfree(huge);
}

TEST_F(ThreadCacheTest, HreallocHandleToHandle) {
  void *h = t1->halloc(16);
  void *h2 = t1->hrealloc(h, 32);
  ASSERT_EQ(h, h2);
}
TEST_F(ThreadCacheTest, HreallocHandleToHuge) {
  void *h = t1->halloc(16);
  void *h2 = t1->hrealloc(h, alaska::huge_object_thresh);
  // The values should not be the same
  ASSERT_NE(h, h2);
  // The new object should be a huge object (not a handle)
  ASSERT_EQ(nullptr, alaska::Mapping::from_handle_safe(h2));
}

TEST_F(ThreadCacheTest, HreallocHugeToHuge) {
  void *h = t1->halloc(alaska::huge_object_thresh + 4096);
  // The old object should be a huge object (not a handle)
  ASSERT_EQ(nullptr, alaska::Mapping::from_handle_safe(h));
  void *h2 = t1->hrealloc(h, alaska::huge_object_thresh);
  // The values should not be the same
  ASSERT_NE(h, h2);
  // The new object should be a huge object (not a handle)
  ASSERT_EQ(nullptr, alaska::Mapping::from_handle_safe(h2));
  // And the old one should have been freed
  ASSERT_FALSE(rt.heap.huge_allocator.owns(h));
}

TEST_F(ThreadCacheTest, HreallocHugeToHandle) {
  void *h = t1->halloc(alaska::huge_object_thresh + 4096);
  // The old object should be a huge object (not a handle)
  ASSERT_EQ(nullptr, alaska::Mapping::from_handle_safe(h));

  void *h2 = t1->hrealloc(h, 32);
  // The values should not be the same
  ASSERT_NE(h, h2);
  // The new object should be a handle
  ASSERT_NE(nullptr, alaska::Mapping::from_handle_safe(h2));
}

// What hrealloc doesn't copy reads as zero to the end of the object, as from halloc: the slot is
// recycled, and on refcount builds a handle left in it would be decremented on the first store or
// the free. Only liballocs' insert, at the very end, is not zero: it moves with a handle.
TEST_F(ThreadCacheTest, HreallocZeroesWhatItDoesNotCopy) {
  size_t reserve = ALASKA_LIBALLOCS_INSERT_RESERVE;
  size_t huge = alaska::huge_object_thresh + 4096;
  struct {
    size_t from, to;
  } cases[] = {{32, 128}, {32, 120}, {128, 40}, {huge, 120}, {32, huge}, {huge, 2 * huge}};
  auto data = [](void *h) { return (unsigned char *)alaska::Mapping::translate(h); };

  for (auto [from, to] : cases) {
    // Leave free slots of the new size full of 0xAB
    std::vector<void *> hs;
    for (int i = 0; i < 64; i++) {
      hs.push_back(t1->halloc(to));
      memset(data(hs.back()), 0xAB, t1->get_size(hs.back()));
    }
    for (void *h : hs) t1->hfree(h);

    void *h = t1->halloc(from);
    bool was_handle = alaska::Mapping::is_handle(h);
    size_t copied = t1->get_size(h) - (was_handle ? reserve : 0);
    memset(data(h), 0x5a, copied);
    if (was_handle) memset(data(h) + copied, 0xCD, reserve);

    h = t1->hrealloc(h, to);
    ASSERT_NE(h, nullptr);
    bool is_handle = alaska::Mapping::is_handle(h);
    if (copied > to) copied = to;
    size_t end = t1->get_size(h) - (is_handle ? reserve : 0);
    for (size_t i = 0; i < end; i++)
      ASSERT_EQ(data(h)[i], i < copied ? 0x5a : 0) << from << " -> " << to << ", byte " << i;
    for (size_t i = 0; was_handle && is_handle && i < reserve; i++)
      ASSERT_EQ(data(h)[end + i], 0xCD) << from << " -> " << to << ", insert byte " << i;
    t1->hfree(h);
  }
}


// A huge object the kernel will not map fails as malloc's does, and a failed
// hrealloc, from a handle or from a huge object, leaves the old object as it was.
TEST_F(ThreadCacheTest, RefusedHugeObjectFails) {
  EXPECT_EQ(t1->halloc(SIZE_MAX / 2), nullptr);

  void *h = t1->halloc(16);
  memset(alaska::Mapping::from_handle_safe(h)->get_pointer(), 0x5a, 16);
  EXPECT_EQ(t1->hrealloc(h, SIZE_MAX / 2), nullptr);
  ASSERT_NE(alaska::Mapping::from_handle_safe(h), nullptr);
  EXPECT_EQ(((unsigned char *)alaska::Mapping::from_handle_safe(h)->get_pointer())[15], 0x5a);

  void *huge = t1->halloc(alaska::huge_object_thresh + 4096);
  ASSERT_NE(huge, nullptr);
  memset(huge, 0x5a, alaska::huge_object_thresh + 4096);
  EXPECT_EQ(t1->hrealloc(huge, SIZE_MAX / 2), nullptr);
  EXPECT_EQ(((unsigned char *)huge)[alaska::huge_object_thresh + 4095], 0x5a);
  t1->hfree(huge);
}


// With every page of the heap taken, an object that needs a new page fails as
// malloc's does, a failed hrealloc leaves the old object as it was, and an object
// that fits a page the cache has is still allocated.
TEST_F(ThreadCacheTest, FullHeapFails) {
  void *h = t1->halloc(16);
  memset(alaska::Mapping::from_handle_safe(h)->get_pointer(), 0x5a, 16);
  void *huge = t1->halloc(alaska::huge_object_thresh + 4096);
  ASSERT_NE(huge, nullptr);
  memset(huge, 0x5a, alaska::huge_object_thresh + 4096);
  while (rt.heap.pm.alloc_page() != nullptr) {
  }

  EXPECT_EQ(t1->halloc(2000), nullptr);
  EXPECT_EQ(t1->hrealloc(h, 2000), nullptr);
  ASSERT_NE(alaska::Mapping::from_handle_safe(h), nullptr);
  EXPECT_EQ(((unsigned char *)alaska::Mapping::from_handle_safe(h)->get_pointer())[15], 0x5a);
  EXPECT_EQ(t1->hrealloc(huge, 2000), nullptr);
  EXPECT_EQ(((unsigned char *)huge)[alaska::huge_object_thresh + 4095], 0x5a);
  EXPECT_NE(t1->halloc(16), nullptr);
  t1->hfree(huge);
}

// With every slot of a table that cannot grow in use, an allocation fails and leaves what it was
// given as it was, instead of aborting; a freed slot can be used again.
TEST_F(ThreadCacheTest, FullHandleTableFails) {
  size_t big = alaska::huge_object_thresh + 4096;
  void *huge = t1->halloc(big);
  ASSERT_NE(huge, nullptr);
  memset(huge, 0x5a, big);
  auto &ht = rt.handle_table;
  void *past = (char *)ht.get_base() + ht.capacity() * alaska::HandleTable::slab_size;
  void *block = mmap(past, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
  ASSERT_EQ(block, past);

  std::vector<void *> hs;
  void *h;
  while ((h = t1->halloc(16)) != nullptr) {
    hs.push_back(h);
    ASSERT_LE(hs.size(), ht.capacity() * alaska::HandleTable::slab_capacity);
  }
  EXPECT_EQ(t1->halloc(16, true), nullptr);
  EXPECT_EQ(t1->hrealloc(huge, 16), nullptr);
  EXPECT_EQ(((unsigned char *)huge)[big - 1], 0x5a);

  t1->hfree(hs.back());
  hs.pop_back();
  EXPECT_NE((h = t1->halloc(16)), nullptr);
  hs.push_back(h);

  munmap(block, 4096);
  for (void *x : hs) t1->hfree(x);
  t1->hfree(huge);
}
#if ALASKA_ENABLE_REFCOUNT
// The backpressure drain runs outside a barrier, on the freeing thread. Another thread's
// queue may hold a decrement recorded for one of the handles it frees, replayed only at the
// next barrier; so the drained slots are not live and not handed out again until the
// barrier's quarantine rotation, and come back after it.
TEST_F(ThreadCacheTest, BackpressureDrainHoldsSlotsUntilABarrier) {
  void *c = t1->halloc(16);
  auto *m = alaska::Mapping::from_handle_safe(c);
  ASSERT_NE(m, nullptr);
  t1->defer_free(c);
  // Enough queued frees to pass the count cap: the queue drains here.
  for (int i = 0; i < 8192; i++)
    t1->defer_free(t1->halloc(16));
  EXPECT_FALSE(rt.handle_table.is_live_handle(m));
  for (int i = 0; i < 4 * 8192; i++)
    ASSERT_NE(t1->halloc(16), c) << "the slot came back after " << i << " allocations";
  t1->quarantine_rotate();
  t1->quarantine_rotate();
  bool back = false;
  for (int i = 0; i < 4 * 8192 && !back; i++)
    back = t1->halloc(16) == c;
  EXPECT_TRUE(back);
}

// A fast free loop parks over a million slots in the quarantine between two barriers that
// work: no warning. Once a barrier has failed, the same number of slots is worth one.
TEST_F(ThreadCacheTest, QuarantineWarnsOnlyAfterAFailedBarrier) {
  const int n = (1 << 20) + 8192;
  testing::internal::CaptureStderr();
  for (int i = 0; i < n; i++)
    t1->defer_free(t1->halloc(16));
  std::string quiet = testing::internal::GetCapturedStderr();
  EXPECT_EQ(quiet.find("freed handle slots"), std::string::npos) << quiet;

  struct Deaf : alaska::BarrierManager {
    bool begin(void) override { return false; }
  } deaf;
  auto *bm = rt.barrier_manager;
  rt.barrier_manager = &deaf;
  ASSERT_TRUE(rt.with_barrier([] {}));
  testing::internal::CaptureStderr();
  for (int i = 0; i < 8192; i++)
    t1->defer_free(t1->halloc(16));
  std::string stuck = testing::internal::GetCapturedStderr();
  rt.barrier_manager = bm;
  EXPECT_NE(stuck.find("freed handle slots"), std::string::npos) << stuck;
}
#endif

#if ALASKA_ENABLE_DEFER_RC
// A logged decrement leaves the count as it is until the drain applies it.
TEST_F(ThreadCacheTest, LoggedDecrementWaitsForTheDrain) {
  void *h = t1->halloc(16);
  auto *m = alaska::Mapping::from_handle_safe(h);
  ASSERT_NE(m, nullptr);
  m->add_refcount(2);
  ASSERT_TRUE(t1->defer_dec(m));
  EXPECT_EQ(m->get_refcount(), 2u);
  EXPECT_TRUE(t1->has_pending());
  t1->drain_dec();
  EXPECT_EQ(m->get_refcount(), 1u);
  EXPECT_FALSE(t1->has_pending());
}

// Another thread logged a decrement for a handle that is then freed outside a barrier. Its slot
// is held back, not live: no allocation gets it, and the drain leaves its word alone (a
// decrement there would land on a new occupant, or corrupt a free-list link).
TEST_F(ThreadCacheTest, LoggedDecrementSkipsAFreedSlot) {
  void *h = t1->halloc(16);
  auto *m = alaska::Mapping::from_handle_safe(h);
  ASSERT_NE(m, nullptr);
  m->add_refcount(1);
  ASSERT_TRUE(t2->defer_dec(m));
  t1->hfree_quarantined(h);
  EXPECT_FALSE(rt.handle_table.is_live_handle(m));
  for (int i = 0; i < 64; i++)
    ASSERT_NE(t1->halloc(16), h) << "the slot came back after " << i << " allocations";
  uint64_t word = *(uint64_t *)m;
  t2->drain_dec();
  EXPECT_EQ(*(uint64_t *)m, word);
  EXPECT_FALSE(t2->has_pending());
}
#endif
