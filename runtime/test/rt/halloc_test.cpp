#include <gtest/gtest.h>
#include <alaska.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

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
