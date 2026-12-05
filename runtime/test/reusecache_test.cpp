// Tests for the Perceus-flavored reuse cache (ALASKA_ENABLE_REUSE_CACHE).
//
// These exercise the SYNCHRONOUS free path directly: ThreadCache::hfree is where
// the cache fires, so the cache is active in this fixture regardless of the
// deferred-free runtime env vars. The whole file is compiled only with the cache
// (see runtime/CMakeLists.txt), so we can assert cache-specific behavior outright.
//
// Key observable: the normal freelist + handle-slab path ALREADY returns the same
// handle + backing on free-then-same-size-alloc (both are LIFO), so identity reuse
// alone does not prove the cache ran. What is unique to the cache is that a stashed
// slot keeps its backing pointer set (get_pointer() == p) during the stash window,
// whereas a normal free overwrites the mapping word with a handle-slab freelist
// link -- so get_pointer() != p.

#include <gtest/gtest.h>
#include <alaska/core/ThreadCache.hpp>
#include <alaska/core/Runtime.hpp>
#include <alaska/alaska.hpp>

class ReuseCacheTest : public ::testing::Test {
 public:
  void SetUp() override {
    t1 = rt.new_threadcache();
    t2 = rt.new_threadcache();
  }
  void TearDown() override {
    rt.del_threadcache(t1);
    rt.del_threadcache(t2);
  }

  alaska::Runtime rt;
  alaska::ThreadCache *t1, *t2;
};


// A uniquely-owned (refcount 0) handle freed synchronously is STASHED, not freed:
// its slot stays live and the next same-size alloc re-hands the same handle+backing.
TEST_F(ReuseCacheTest, StashKeepsSlotLiveAndReuses) {
  void *h1 = t1->halloc(48);
  auto *m1 = alaska::Mapping::from_handle_safe(h1);
  void *p1 = alaska::Mapping::translate(h1);

  t1->hfree(h1);
  // Stashed, not returned to the handle table -> the slot still points at its backing.
  ASSERT_EQ(m1->get_pointer(), p1);

  void *h2 = t1->halloc(48);
  ASSERT_EQ(h1, h2);
  ASSERT_EQ(p1, alaska::Mapping::translate(h2));
}


// dev-rc: an object records its class's size, not the request, so a stashed slot
// serves any request of its class, with that size.
TEST_F(ReuseCacheTest, ReuseServesAnyRequestOfTheClass) {
  // 152 and 160 both land in the 160-byte class (with liballocs' insert, if the
  // build reserves one).
  constexpr size_t r = alaska::insert_reserve;
  void *h1 = t1->halloc(152 - r);
  auto *m1 = alaska::Mapping::from_handle_safe(h1);
  void *p1 = alaska::Mapping::translate(h1);
  t1->hfree(h1);
  ASSERT_EQ(m1->get_pointer(), p1);

  void *h2 = t1->halloc(160 - r);
  ASSERT_EQ(h1, h2);
  ASSERT_EQ(p1, alaska::Mapping::translate(h2));
  ASSERT_EQ(t1->get_size(h2), 160u);
}


// A reused handle starts as a new one does: refcount 0.
TEST_F(ReuseCacheTest, ReusedHandleStartsAtZero) {
  void *h1 = t1->halloc(48);
  auto *m1 = alaska::Mapping::from_handle_safe(h1);
  void *p1 = alaska::Mapping::translate(h1);
  m1->inc_refcount();
  t1->hfree(h1);  // refcount 1: still uniquely owned, stashed
  ASSERT_EQ(m1->get_pointer(), p1);

  void *h2 = t1->halloc(48);
  ASSERT_EQ(h1, h2);
  ASSERT_EQ(m1->get_refcount(), 0u);
}


// refcount > 1 is NOT uniquely owned: the cache must decline and free normally.
TEST_F(ReuseCacheTest, RefcountGreaterThanOneDeclines) {
  void *h1 = t1->halloc(48);
  auto *m1 = alaska::Mapping::from_handle_safe(h1);
  void *p1 = alaska::Mapping::translate(h1);
  m1->inc_refcount();
  m1->inc_refcount();
  ASSERT_EQ(m1->get_refcount(), 2u);

  testing::internal::CaptureStdout();  // hfree warns about the count
  t1->hfree(h1);
  testing::internal::GetCapturedStdout();
  // Declined -> the normal free overwrote the backing pointer (not stashed).
  ASSERT_NE(m1->get_pointer(), p1);
}


// A remote free (object owned by t1, freed via t2) must NOT stash into t2's cache;
// it takes the unchanged remote-free path. t1's later same-size alloc therefore does
// not reuse the remotely-freed backing.
TEST_F(ReuseCacheTest, RemoteFreeDoesNotStash) {
  void *h1 = t1->halloc(48);
  void *p1 = alaska::Mapping::translate(h1);

  t2->hfree(h1);  // remote free (t2 does not own t1's page)

  void *h2 = t1->halloc(48);
  ASSERT_NE(p1, alaska::Mapping::translate(h2));
}


// With the per-class slot already occupied, a second same-class free cannot stash and
// must fall through to the normal free; the first (stashed) entry is reused next.
TEST_F(ReuseCacheTest, OccupiedSlotFallsThrough) {
  void *h1 = t1->halloc(48);
  void *h2 = t1->halloc(48);
  auto *m1 = alaska::Mapping::from_handle_safe(h1);
  auto *m2 = alaska::Mapping::from_handle_safe(h2);
  void *p1 = alaska::Mapping::translate(h1);
  void *p2 = alaska::Mapping::translate(h2);

  t1->hfree(h1);  // cache empty -> stashed (backing pointer preserved)
  ASSERT_EQ(m1->get_pointer(), p1);
  t1->hfree(h2);  // cache occupied -> normal free (backing pointer not preserved)
  ASSERT_NE(m2->get_pointer(), p2);

  void *h3 = t1->halloc(48);  // reuses the stashed h1
  ASSERT_EQ(h3, h1);
  ASSERT_EQ(p1, alaska::Mapping::translate(h3));
}


// The drain's and the GC's frees never stash: allow_reuse = false.
TEST_F(ReuseCacheTest, FreeWithoutReuseDoesNotStash) {
  void *h1 = t1->halloc(48);
  auto *m1 = alaska::Mapping::from_handle_safe(h1);
  void *p1 = alaska::Mapping::translate(h1);

  t1->hfree(h1, /*allow_reuse=*/false);
  ASSERT_NE(m1->get_pointer(), p1);
}


// A flush frees the stashed handle through the given cache: the slot is free and
// its object goes back to its page.
TEST_F(ReuseCacheTest, FlushFreesTheStash) {
  void *h1 = t1->halloc(48);
  auto *m1 = alaska::Mapping::from_handle_safe(h1);
  void *p1 = alaska::Mapping::translate(h1);
  t1->hfree(h1);
  ASSERT_EQ(m1->get_pointer(), p1);

  t1->flush_reuse_cache(*t2);  // as the barrier does, through its own cache
  ASSERT_FALSE(rt.handle_table.is_live_handle(m1));
}
