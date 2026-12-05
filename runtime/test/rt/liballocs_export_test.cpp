#include <gtest/gtest.h>
#include <alaska.h>
#include <stdint.h>
#include <string.h>
#include <atomic>

// What liballocs sees of alaska: the metadata queries in rt/liballocs_export.cpp
// and the notifications rt/halloc.cpp and the GC send it. The hooks liballocs
// defines are defined here instead, and record each call. Like liballocs, the
// alloc hook seeds the object's trailing insert, at base + alaska_object_size(base)
// - sizeof(struct insert), when the build reserves one -- in these tests only: the
// other tests of this binary see the hooks too, and some check a whole object.

#ifndef ALASKA_LIBALLOCS_INSERT_RESERVE
#define ALASKA_LIBALLOCS_INSERT_RESERVE 0
#endif
static constexpr size_t kReserve = ALASKA_LIBALLOCS_INSERT_RESERVE;
// An insert as liballocs seeds it: lifetime policy 1 (its GC policy) only.
static constexpr uint64_t kInsert = 0x2ull << 60;

enum Kind { ALLOC, FREE, REALLOC };
struct Event {
  Kind kind;
  void *base, *new_base;  // for FREE, new_base is the handle base still led to
  unsigned long size;
};
// The free hook can run on the barrier thread with the world stopped: no locks.
static constexpr size_t kMaxEvents = 1 << 16;
static Event g_events[kMaxEvents];
static std::atomic<size_t> g_nevents{0};
static bool g_seed = false;

static void record(Kind kind, void *base, void *new_base, unsigned long size) {
  size_t i = g_nevents.fetch_add(1);
  if (i < kMaxEvents) g_events[i] = {kind, base, new_base, size};
}

static uint64_t *insert_of(void *base) {
  return (uint64_t *)((char *)base + alaska_object_size(base) - kReserve);
}

extern "C" void __liballocs_notify_alaska_alloc(void *base, unsigned long size) {
  record(ALLOC, base, nullptr, size);
  if (kReserve && g_seed) *insert_of(base) = kInsert;
}
// liballocs keys its record by handle, which it finds from the base: the base
// must still lead to it.
extern "C" void __liballocs_notify_alaska_free(void *base) {
  record(FREE, base, alaska_handle_for(base), 0);
}
extern "C" void __liballocs_notify_alaska_realloc(void *old_base, void *new_base,
    unsigned long size) {
  record(REALLOC, old_base, new_base, size);
}

static size_t count(Kind kind, void *base = nullptr) {
  size_t n = g_nevents.load(), c = 0;
  if (n > kMaxEvents) n = kMaxEvents;
  for (size_t i = 0; i < n; i++)
    if (g_events[i].kind == kind && (base == nullptr || g_events[i].base == base)) c++;
  return c;
}

static const Event *find(Kind kind, void *base) {
  size_t n = g_nevents.load();
  if (n > kMaxEvents) n = kMaxEvents;
  for (size_t i = 0; i < n; i++)
    if (g_events[i].kind == kind && g_events[i].base == base) return &g_events[i];
  return nullptr;
}

// The backing base of what alaska_halloc returned: a handle's translation, or
// the raw pointer itself.
static char *base_of(void *p) { return (char *)alaska_translate(p); }
static bool alaska_is_handle_ptr(void *p) { return base_of(p) != (char *)p; }

// A handle, a raw object in a page run, a raw object in its own mapping.
static constexpr size_t kSizes[] = {40, 8192, 1 << 20};

class Liballocs : public ::testing::Test {
 public:
  void SetUp() override {
    g_nevents = 0;
    g_seed = true;
  }
  void TearDown() override { g_seed = false; }
};

TEST_F(Liballocs, HeapRange) {
  char *start = (char *)alaska_heap_start();
  unsigned long size = alaska_heap_size();
  ASSERT_NE(start, nullptr);
  ASSERT_GT(size, 0ul);
  void *h = alaska_halloc(40);
  void *p = alaska_halloc(8192);
  EXPECT_GE(base_of(h), start);
  EXPECT_LT(base_of(h), start + size);
  // a raw object is outside: liballocs takes that for a huge object
  EXPECT_TRUE((char *)p < start || (char *)p >= start + size);
  alaska_hfree(h);
  alaska_hfree(p);
}

TEST_F(Liballocs, InteriorPointersResolve) {
  for (size_t sz : kSizes) {
    void *p = alaska_halloc(sz);
    ASSERT_NE(p, nullptr);
    char *base = base_of(p);
    unsigned long size = alaska_object_size(base);
    EXPECT_GE(size, sz + kReserve) << sz;
    EXPECT_EQ(alaska_object_base(base), base) << sz;
    EXPECT_EQ(alaska_object_base(base + 5), base) << sz;
    EXPECT_EQ(alaska_object_base(base + size / 2), base) << sz;
    EXPECT_EQ(alaska_object_base(base + size - 1), base) << sz;
    EXPECT_NE(alaska_object_base(base + size), base) << sz;
    EXPECT_EQ(alaska_object_size(base + size - 1), size) << sz;
    EXPECT_EQ(alaska_liballocs_backing_base(p), base) << sz;
    alaska_hfree(p);
  }
}

TEST_F(Liballocs, ForeignPointersDoNotResolve) {
  int local;
  void *m = malloc(32);
  EXPECT_EQ(alaska_object_base(&local), nullptr);
  EXPECT_EQ(alaska_object_size(&local), 0ul);
  EXPECT_EQ(alaska_object_base(m), nullptr);
  EXPECT_EQ(alaska_object_base(nullptr), nullptr);
  void *b;
  unsigned long s;
  EXPECT_EQ(alaska_heap_page_extent(&local, &b, &s), 0);
  free(m);
}

TEST_F(Liballocs, HandleFor) {
  void *h = alaska_halloc(40);
  char *base = base_of(h);
  EXPECT_EQ(alaska_handle_for(base), h);
  EXPECT_EQ(alaska_handle_for(base + 5), (char *)h + 5);
  void *p = alaska_halloc(8192);
  EXPECT_EQ(alaska_handle_for(p), nullptr);  // a raw object has none
  alaska_hfree(h);
  alaska_hfree(p);
}

TEST_F(Liballocs, PageExtentHoldsTheObject) {
  for (size_t sz : kSizes) {
    void *p = alaska_halloc(sz);
    char *base = base_of(p);
    void *eb = nullptr;
    unsigned long es = 0;
    ASSERT_EQ(alaska_heap_page_extent(base, &eb, &es), 1) << sz;
    EXPECT_LE((char *)eb, base) << sz;
    EXPECT_GE((char *)eb + es, base + alaska_object_size(base)) << sz;
    alaska_hfree(p);
  }
}

TEST_F(Liballocs, AllocAndFreeNotifyOnce) {
  for (size_t sz : kSizes) {
    g_nevents = 0;
    void *p = alaska_halloc(sz);
    char *base = base_of(p);
    EXPECT_EQ(count(ALLOC), 1u) << sz;
    auto *e = find(ALLOC, base);
    ASSERT_NE(e, nullptr) << sz;
    EXPECT_EQ(e->size, sz);
    if (kReserve) EXPECT_EQ(*insert_of(base), kInsert) << sz;  // not zeroed after the hook
    alaska_hfree(p);
    EXPECT_EQ(count(FREE), 1u) << sz;
    if (alaska_is_handle_ptr(p)) EXPECT_EQ(find(FREE, base)->new_base, p) << sz;
    EXPECT_EQ(count(FREE, base), 1u) << sz;
    EXPECT_EQ(count(ALLOC), 1u) << sz;
  }
}

TEST_F(Liballocs, CallocNotifies) {
  void *p = alaska_hcalloc(10, 4);
  auto *e = find(ALLOC, base_of(p));
  ASSERT_NE(e, nullptr);
  EXPECT_EQ(e->size, 40ul);
  alaska_hfree(p);
}

// a4f85fad: as malloc(0), an object, distinct, and liballocs is told of it.
TEST_F(Liballocs, HallocZeroIsAnObject) {
  void *a = alaska_halloc(0);
  void *b = alaska_halloc(0);
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);
  EXPECT_NE(a, b);
  auto *e = find(ALLOC, base_of(a));
  ASSERT_NE(e, nullptr);
  EXPECT_EQ(e->size, 0ul);
  EXPECT_GE(alaska_object_size(base_of(a)), kReserve);
  alaska_hfree(a);
  alaska_hfree(b);
}

TEST_F(Liballocs, ReallocNullAndZero) {
  void *p = alaska_hrealloc(nullptr, 40);
  char *base = base_of(p);
  EXPECT_EQ(count(ALLOC, base), 1u);
  EXPECT_EQ(alaska_hrealloc(p, 0), nullptr);
  ASSERT_EQ(count(FREE, base), 1u);
  EXPECT_EQ(find(FREE, base)->new_base, p);
}

// 7d0710b3: the handle stays, liballocs' record follows it to the new backing,
// and the insert moves to the new end, where liballocs reads it.
TEST_F(Liballocs, ReallocHandleToHandle) {
  void *h = alaska_halloc(40);
  char *old_base = base_of(h);
  g_nevents = 0;
  void *r = alaska_hrealloc(h, 200);
  ASSERT_EQ(r, h);
  char *new_base = base_of(h);
  EXPECT_NE(new_base, old_base);
  EXPECT_EQ(count(ALLOC), 0u);
  EXPECT_EQ(count(FREE), 0u);
  ASSERT_EQ(count(REALLOC), 1u);
  auto *e = find(REALLOC, old_base);
  ASSERT_NE(e, nullptr);
  EXPECT_EQ(e->new_base, new_base);
  EXPECT_EQ(e->size, 200ul);
  EXPECT_GE(alaska_object_size(new_base), 200 + kReserve);
  if (kReserve) EXPECT_EQ(*insert_of(new_base), kInsert);
  alaska_hfree(h);
}

TEST_F(Liballocs, ReallocInPlace) {
  void *h = alaska_halloc(33);
  char *base = base_of(h);
  g_nevents = 0;
  ASSERT_EQ(alaska_hrealloc(h, 34), h);
  ASSERT_EQ(base_of(h), base);
  auto *e = find(REALLOC, base);
  ASSERT_NE(e, nullptr);
  EXPECT_EQ(e->new_base, base);
  EXPECT_EQ(e->size, 34ul);
  EXPECT_EQ(count(ALLOC) + count(FREE), 0u);
  if (kReserve) EXPECT_EQ(*insert_of(base), kInsert);
  alaska_hfree(h);
}

// 88f09484: across the 4 KB line the value changes; the old object's record is
// dropped and the new one's seeded afresh (its insert included).
TEST_F(Liballocs, ReallocAcrossTheHandleLine) {
  struct {
    size_t from, to;
  } cases[] = {{40, 8192}, {8192, 40}, {8192, 1 << 20}, {1 << 20, 8192}};
  for (auto c : cases) {
    void *p = alaska_halloc(c.from);
    memset(base_of(p), 0x5a, c.from);
    char *old_base = base_of(p);
    g_nevents = 0;
    void *q = alaska_hrealloc(p, c.to);
    ASSERT_NE(q, nullptr);
    EXPECT_NE(q, p) << c.from << " -> " << c.to;
    char *new_base = base_of(q);
    EXPECT_EQ(count(REALLOC), 0u) << c.from << " -> " << c.to;
    EXPECT_EQ(count(FREE), 1u) << c.from << " -> " << c.to;
    EXPECT_EQ(count(FREE, old_base), 1u) << c.from << " -> " << c.to;
    if (alaska_is_handle_ptr(p)) {
      ASSERT_NE(find(FREE, old_base), nullptr);
      EXPECT_EQ(find(FREE, old_base)->new_base, p) << c.from << " -> " << c.to;
    }
    ASSERT_EQ(count(ALLOC), 1u) << c.from << " -> " << c.to;
    auto *e = find(ALLOC, new_base);
    ASSERT_NE(e, nullptr) << c.from << " -> " << c.to;
    EXPECT_EQ(e->size, c.to);
    if (kReserve) EXPECT_EQ(*insert_of(new_base), kInsert) << c.from << " -> " << c.to;
    size_t kept = c.from < c.to ? c.from : c.to;
    for (size_t i = 0; i < kept; i++)
      if ((unsigned char)new_base[i] != 0x5a) {
        ADD_FAILURE() << c.from << " -> " << c.to << ": byte " << i;
        break;
      }
    alaska_hfree(q);
  }
}
