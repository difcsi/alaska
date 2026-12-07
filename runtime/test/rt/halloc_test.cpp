#include <gtest/gtest.h>
#include <alaska.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>
#include <pthread.h>
#include <chrono>
#include <thread>
#include <alaska/core/Runtime.hpp>

// libalaska's C API, through the runtime its constructor sets up.

TEST(RtHalloc, SmallIsAHandle) {
  void *h = alaska_halloc(32);
  ASSERT_NE(h, nullptr);
  EXPECT_LT((intptr_t)h, 0);
  EXPECT_GE(alaska_usable_size(h), 32ul);
  alaska_hfree(h);
}

// nmemb * size wraps: calloc fails, it does not hand out the wrapped size.
TEST(RtHalloc, CallocOverflowFails) {
  errno = 0;
  EXPECT_EQ(alaska_hcalloc(SIZE_MAX / 16 + 2, 16), nullptr);  // wraps to 16: a handle
  EXPECT_EQ(errno, ENOMEM);
  errno = 0;
  EXPECT_EQ(alaska_hcalloc(SIZE_MAX / 4096 + 3, 4096), nullptr);  // wraps to 8192: raw
  EXPECT_EQ(errno, ENOMEM);
}

TEST(RtHalloc, LargeIsRaw) {
  void *p = alaska_halloc(8192);
  ASSERT_NE(p, nullptr);
  EXPECT_GT((intptr_t)p, 0);
  alaska_hfree(p);
}

// liballocs' insert ends the object and is not the program's: the usable size,
// which a program may grow into, stops short of it, for a handle and a raw object.
TEST(RtHalloc, UsableSizeLeavesOutTheInsert) {
  size_t reserve = alaska_liballocs_insert_reserve();
  for (size_t size : {24ul, 8192ul}) {
    void *p = alaska_halloc(size);
    ASSERT_NE(p, nullptr);
    EXPECT_GE(alaska_usable_size(p), size);
    EXPECT_EQ(alaska_usable_size(p) + reserve, alaska_object_size(alaska_translate(p))) << size;
    alaska_hfree(p);
  }
}

static size_t resident_pages(void *p, size_t size) {
  long page = sysconf(_SC_PAGESIZE);
  uintptr_t start = (uintptr_t)p & ~(uintptr_t)(page - 1);
  size_t len = (uintptr_t)p + size - start;
  std::vector<unsigned char> vec((len + page - 1) / page);
  if (mincore((void *)start, len, vec.data()) != 0) return (size_t)-1;
  size_t resident = 0;
  for (auto v : vec) resident += v & 1;
  return resident;
}

TEST(RtHalloc, LargeIsNotTouched) {
  // Raw memory comes from fresh or MADV_DONTNEED'd pages, already zero: halloc
  // must not fault the object in.
  constexpr size_t size = 64ul << 20;
  void *p = alaska_halloc(size);
  ASSERT_NE(p, nullptr);
  // a huge page may be faulted by the header write; the bug made every page resident
  EXPECT_LT(resident_pages(p, size), size / 4096 / 8);
  alaska_hfree(p);
}

TEST(RtHalloc, ReallocToLargeTouchesOnlyTheCopy) {
  constexpr size_t size = 64ul << 20;
  void *h = alaska_halloc(32);
  void *p = alaska_hrealloc(h, size);
  ASSERT_NE(p, nullptr);
  // a huge page may be faulted by the header write; the bug made every page resident
  EXPECT_LT(resident_pages(p, size), size / 4096 / 8);
  alaska_hfree(p);
}

// A pthread key made after alaska's has its destructor run after alaska's has
// deleted the thread's cache: what it allocates, frees or counts goes to a fresh
// cache, not to the deleted one, and that cache goes too.
static int g_dtor_caches = -1;
static void *g_dtor_keep = nullptr;

static int live_caches(void) {
  auto &rt = alaska::Runtime::get();
  rt.tcs_lock.lock();
  int n = rt.tcs.size();
  rt.tcs_lock.unlock();
  return n;
}

static void late_key_dtor(void *) {
  int before = live_caches();  // the thread's own cache is deleted
  void *h = alaska_halloc(16);
  g_dtor_caches = live_caches() - before;
  memset(alaska_translate(h), 1, 16);
  alaska_hfree(h);
#if ALASKA_ENABLE_REFCOUNT
  alaska_inc_refcount(g_dtor_keep);  // logged on -defer: into this thread's log
#endif
}

static void *late_key_thread(void *key) {
  alaska_hfree(alaska_halloc(16));  // this thread's cache, and alaska's key, now
  pthread_setspecific(*(pthread_key_t *)key, (void *)1);
  return nullptr;
}

TEST(RtHalloc, AKeyDestructorAfterAlaskasGetsAFreshCache) {
  pthread_key_t key;
  ASSERT_EQ(pthread_key_create(&key, late_key_dtor), 0);
  g_dtor_keep = alaska_halloc(16);
  // The barrier thread makes its own cache at its first tick: past it.
  std::this_thread::sleep_for(std::chrono::milliseconds(3 * alaska_barrier_period_ms()));
  int caches = live_caches();
  pthread_t t;
  ASSERT_EQ(pthread_create(&t, nullptr, late_key_thread, &key), 0);
  pthread_join(t, nullptr);
  EXPECT_EQ(g_dtor_caches, 1);           // a fresh one: not the deleted one
  EXPECT_EQ(live_caches(), caches);      // and it went in a later round
#if ALASKA_ENABLE_REFCOUNT
  EXPECT_EQ(alaska_get_refcount(g_dtor_keep), 1ul);
  alaska_dec_refcount(g_dtor_keep);
#endif
  alaska_hfree(g_dtor_keep);
  pthread_key_delete(key);
}
