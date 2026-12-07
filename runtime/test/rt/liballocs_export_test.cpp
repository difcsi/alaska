#include <gtest/gtest.h>
#include <alaska.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <atomic>
#include <string>
#include <thread>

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
  // For FREE, new_base is the complement of the handle the base still led to:
  // the events are in a global, which the GC scans for handles.
  void *base, *new_base;
  unsigned long size;
};
// The free hook can run on the barrier thread: it records without a lock.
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
// Frees told of an object that was already gone (its address may be another's).
static std::atomic<int> g_late_frees{0};
// liballocs' free notice takes its locks, which a thread stopped by a barrier may
// hold: with g_notice_locks, this one takes g_liballocs_lock. Its holder lets go
// once g_lock_wanted: a notice given with the world running, or the test's
// reclaim returned. One given with the world stopped waits for good.
static bool g_notice_locks = false;
static pthread_mutex_t g_liballocs_lock = PTHREAD_MUTEX_INITIALIZER;
static std::atomic<bool> g_lock_wanted{false};
static std::atomic<int> g_notified_stopped{0};  // notices given with the world stopped
extern "C" void __liballocs_notify_alaska_free(void *base) {
  if (g_notice_locks) {
    if (!alaska_world_stopped_by_me()) g_lock_wanted = true;
    pthread_mutex_lock(&g_liballocs_lock);
    pthread_mutex_unlock(&g_liballocs_lock);
  }
  if (alaska_world_stopped_by_me()) g_notified_stopped++;
  if (alaska_object_base(base) != base) g_late_frees++;
  record(FREE, base, (void *)~(uintptr_t)alaska_handle_for(base), 0);
}
extern "C" void __liballocs_notify_alaska_realloc(void *old_base, void *new_base,
    unsigned long size) {
  record(REALLOC, old_base, new_base, size);
}

// The base whose object liballocs' manual policy holds. (A liballocs with
// lifetime policies has this query, in every build.)
static void *volatile g_held_base;
extern "C" int __liballocs_alaska_manual_pinned(void *base) {
  return base != nullptr && base == g_held_base;
}

static size_t count(Kind kind, void *base = nullptr) {
  size_t n = g_nevents.load(), c = 0;
  if (n > kMaxEvents) n = kMaxEvents;
  for (size_t i = 0; i < n; i++)
    if (g_events[i].kind == kind && (base == nullptr || g_events[i].base == base)) c++;
  return c;
}

static void *freed_handle(const Event *e) { return (void *)~(uintptr_t)e->new_base; }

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

// A refcount build queues the program's frees; a barrier drains the queues, and
// the drain must not tell liballocs a second time.
static void drain(void) {
#if ALASKA_ENABLE_REFCOUNT
  alaska_refcount_reclaim();
#endif
}

class Liballocs : public ::testing::Test {
 public:
  void SetUp() override {
    g_nevents = 0;
    g_seed = true;
  }
  void TearDown() override { g_seed = false; }
};

// Spawn this binary again, listing its tests, and return its stderr: what the
// runtime says at load.
static std::string load_messages(void) {
  int fds[2];
  if (pipe(fds) != 0) return "pipe failed";
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_adddup2(&fa, fds[1], 2);
  posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
  posix_spawn_file_actions_addclose(&fa, fds[0]);
  char self[] = "/proc/self/exe", list[] = "--gtest_list_tests";
  char *argv[] = {self, list, nullptr};
  pid_t pid;
  extern char **environ;
  int rc = posix_spawn(&pid, "/proc/self/exe", &fa, nullptr, argv, environ);
  posix_spawn_file_actions_destroy(&fa);
  close(fds[1]);
  std::string out;
  char buf[512];
  ssize_t n;
  while ((n = read(fds[0], buf, sizeof buf)) > 0) out.append(buf, (size_t)n);
  close(fds[0]);
  if (rc == 0) waitpid(pid, nullptr, 0);
  return out;
}

// These hooks are an older liballocs': no release hand-off. The GC frees dead
// handles itself, asking only about the manual policy (below), and says so once.
TEST_F(Liballocs, AnOlderLiballocsIsNamedOnce) {
  std::string err = load_messages();
  const char *msg = "alaska: liballocs has no __liballocs_alaska_release";
  size_t at = err.find(msg);
  EXPECT_NE(at, std::string::npos) << err;
  if (at != std::string::npos) { EXPECT_EQ(err.find(msg, at + 1), std::string::npos) << err; }
}

// liballocs uses inserts only if alaska reserves room for them.
TEST_F(Liballocs, InsertReserveIsReported) {
  EXPECT_EQ(alaska_liballocs_insert_reserve(), (unsigned long)kReserve);
}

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
    // One past the end is the next slot's header, or the first byte of a run or
    // mapping: never an object's data.
    EXPECT_EQ(alaska_object_base(base + size), nullptr) << sz;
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
    if (kReserve) { EXPECT_EQ(*insert_of(base), kInsert) << sz; }  // not zeroed after the hook
    alaska_hfree(p);
    EXPECT_EQ(count(FREE), 1u) << sz;
    if (alaska_is_handle_ptr(p)) { EXPECT_EQ(freed_handle(find(FREE, base)), p) << sz; }
    EXPECT_EQ(count(FREE, base), 1u) << sz;
    EXPECT_EQ(count(ALLOC), 1u) << sz;
    drain();
    EXPECT_EQ(count(FREE, base), 1u) << sz;
  }
}

TEST_F(Liballocs, CallocNotifies) {
  struct {
    size_t nmemb, size;
  } cases[] = {{10, 4}, {2, 4096}, {16, 65536}};  // a handle, a page run, a mapping
  for (auto c : cases) {
    void *p = alaska_hcalloc(c.nmemb, c.size);
    ASSERT_NE(p, nullptr);
    auto *e = find(ALLOC, base_of(p));
    ASSERT_NE(e, nullptr) << c.nmemb * c.size;
    EXPECT_EQ(e->size, c.nmemb * c.size);
    void *base = e->base;
    alaska_hfree(p);
    EXPECT_EQ(count(FREE, base), 1u) << c.nmemb * c.size;
  }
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
  for (size_t sz : kSizes) {
    g_nevents = 0;
    void *p = alaska_hrealloc(nullptr, sz);
    char *base = base_of(p);
    ASSERT_EQ(count(ALLOC, base), 1u) << sz;
    EXPECT_EQ(find(ALLOC, base)->size, sz);
    EXPECT_EQ(alaska_hrealloc(p, 0), nullptr);
    ASSERT_EQ(count(FREE, base), 1u) << sz;
    if (alaska_is_handle_ptr(p)) { EXPECT_EQ(freed_handle(find(FREE, base)), p) << sz; }
    drain();
    EXPECT_EQ(count(FREE, base), 1u) << sz;
  }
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
  if (kReserve) { EXPECT_EQ(*insert_of(new_base), kInsert); }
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
  if (kReserve) { EXPECT_EQ(*insert_of(base), kInsert); }
  alaska_hfree(h);
}

// 88f09484: across the 4 KB line the value changes; the old object's record is
// dropped and the new one's made afresh.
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
    drain();  // the old handle of a handle->raw realloc waits for it
    EXPECT_EQ(count(FREE, old_base), 1u) << c.from << " -> " << c.to;
    if (alaska_is_handle_ptr(p)) {
      ASSERT_NE(find(FREE, old_base), nullptr);
      EXPECT_EQ(freed_handle(find(FREE, old_base)), p) << c.from << " -> " << c.to;
    }
    ASSERT_EQ(count(ALLOC), 1u) << c.from << " -> " << c.to;
    auto *e = find(ALLOC, new_base);
    ASSERT_NE(e, nullptr) << c.from << " -> " << c.to;
    EXPECT_EQ(e->size, c.to);
    if (kReserve) { EXPECT_EQ(*insert_of(new_base), kInsert) << c.from << " -> " << c.to; }
    size_t kept = c.from < c.to ? c.from : c.to;
    for (size_t i = 0; i < kept; i++)
      if ((unsigned char)new_base[i] != 0x5a) {
        ADD_FAILURE() << c.from << " -> " << c.to << ": byte " << i;
        break;
      }
    alaska_hfree(q);
  }
}

#if ALASKA_ENABLE_REUSE_CACHE
// The reuse cache keeps a handle the program frees and hands it out again, same
// handle and base: liballocs sees it freed once and allocated again, and the
// barrier's flush of the cache does not tell it a second time. Only a
// synchronous free stashes, so these run under ALASKA_NO_FREE_DEC_DEFER=1, a
// ctest of their own (runtime/CMakeLists.txt). The periodic barrier may flush a
// stash before the test sees it: each tries again.
class LiballocsReuse : public Liballocs {
 public:
  void SetUp() override {
    if (getenv("ALASKA_NO_FREE_DEC_DEFER") == nullptr) {
      GTEST_SKIP() << "only a synchronous free stashes: run with ALASKA_NO_FREE_DEC_DEFER=1";
    }
    Liballocs::SetUp();
  }
};

// The kinds of the events for `base`, in order.
static std::string kinds_of(void *base) {
  std::string out;
  size_t n = g_nevents.load();
  if (n > kMaxEvents) n = kMaxEvents;
  for (size_t i = 0; i < n; i++)
    if (g_events[i].base == base) out += "AFR"[g_events[i].kind];
  return out;
}

// 48 bytes is class 48, but class 64 with an 8-byte reserve: a reuse lookup that
// forgot the reserve would look in the wrong class and miss the stash.
static constexpr size_t kReuseSize = 48;

// The last event of `kind` for `base`.
static const Event *find_last(Kind kind, void *base) {
  size_t n = g_nevents.load();
  if (n > kMaxEvents) n = kMaxEvents;
  for (size_t i = n; i-- > 0;)
    if (g_events[i].kind == kind && g_events[i].base == base) return &g_events[i];
  return nullptr;
}

TEST_F(LiballocsReuse, FreeStashReuse) {
  bool reused = false;
  for (int attempt = 0; attempt < 10 && !reused; attempt++) {
    g_nevents = 0;
    void *h = alaska_halloc(kReuseSize);
    char *base = base_of(h);
    alaska_hfree(h);
    if (!alaska_is_live_handle(h)) continue;  // not stashed, or flushed already
    void *r = alaska_halloc(kReuseSize);
    if (r != h || base_of(r) != base) {
      alaska_hfree(r);
      continue;
    }
    reused = true;
    EXPECT_EQ(kinds_of(base), "AFA");
    // the reuse's own notification: the request, not the class or reserve
    auto *e = find_last(ALLOC, base);
    ASSERT_NE(e, nullptr);
    EXPECT_NE(e, find(ALLOC, base));
    EXPECT_EQ(e->size, kReuseSize);
    // reused objects are zeroed and seeded again
    if (kReserve) {
      EXPECT_EQ(*insert_of(base), kInsert);
    }
    alaska_hfree(r);
  }
  EXPECT_TRUE(reused);
}

TEST_F(LiballocsReuse, FlushDoesNotNotifyAgain) {
  bool stashed = false;
  for (int attempt = 0; attempt < 10 && !stashed; attempt++) {
    g_nevents = 0;
    void *h = alaska_halloc(kReuseSize);
    char *base = base_of(h);
    alaska_hfree(h);
    stashed = alaska_is_live_handle(h);
    alaska_refcount_reclaim();  // the barrier flushes every reuse cache
    EXPECT_FALSE(alaska_is_live_handle(h));
    EXPECT_EQ(count(FREE, base), 1u);
    EXPECT_EQ(count(ALLOC, base), 1u);
  }
  EXPECT_TRUE(stashed);
}
#endif

// liballocs hears of the old object while it is still there, whichever side is
// raw: once freed, its address may already be a new object's.
TEST_F(Liballocs, ReallocTellsOfTheOldObjectBeforeFreeingIt) {
  struct {
    size_t from, to;
  } cases[] = {{40, 8192}, {8192, 40}, {8192, 1 << 20}, {1 << 20, 8192}, {8192, 16384}};
  for (auto c : cases) {
    g_late_frees = 0;
    void *p = alaska_halloc(c.from);
    void *q = alaska_hrealloc(p, c.to);
    ASSERT_NE(q, nullptr);
    EXPECT_EQ(g_late_frees.load(), 0) << c.from << " -> " << c.to;
    alaska_hfree(q);
  }
}

// Across the line too the object keeps its insert, and with it the lifetime
// policies a client attached (here the manual one, bit 0): only liballocs' record
// is made afresh.
TEST_F(Liballocs, ReallocAcrossTheHandleLineKeepsTheInsert) {
  if (!kReserve) GTEST_SKIP() << "no insert in this build";
  constexpr uint64_t kPinned = kInsert | (0x1ull << 60);
  struct {
    size_t from, to;
  } cases[] = {{40, 8192}, {8192, 40}, {8192, 1 << 20}, {1 << 20, 8192}};
  for (auto c : cases) {
    void *p = alaska_halloc(c.from);
    *insert_of(base_of(p)) = kPinned;
    void *q = alaska_hrealloc(p, c.to);
    ASSERT_NE(q, nullptr);
    EXPECT_EQ(*insert_of(base_of(q)), kPinned) << c.from << " -> " << c.to;
    alaska_hfree(q);
  }
}

#if ALASKA_ENABLE_REFCOUNT && ALASKA_ENABLE_CYCLE_COLLECTION
// The GC frees a dead handle without the program's hfree; liballocs is told all
// the same, with the object's base (rt/refcount.cpp gc_let_go). An object
// liballocs' manual lifetime policy holds is kept, by the reclaim and as a root
// of the cycle collector. As in reclaim_test.cpp, an unreferenced handle is kept
// only as its complement, and dead stack and registers are scrubbed first.


static uintptr_t hide(void *h) { return ~(uintptr_t)h; }
static void *unhide(uintptr_t x) { return (void *)~x; }
static bool freed(uintptr_t hidden) { return !alaska_is_live_handle(unhide(hidden)); }

__attribute__((noinline)) static void scrub(void) {
  volatile char buf[64 * 1024];
  for (size_t i = 0; i < sizeof(buf); i += 8) *(volatile uint64_t *)&buf[i] = 0;
  __asm__ volatile("xor %%eax, %%eax\n\txor %%ecx, %%ecx\n\txor %%edx, %%edx\n\t"
                   "xor %%esi, %%esi\n\txor %%edi, %%edi\n\txor %%r8d, %%r8d\n\t"
                   "xor %%r9d, %%r9d\n\txor %%r10d, %%r10d\n\txor %%r11d, %%r11d" ::
                       : "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "memory");
}

#define CLEAR_SAVED_REGS()                                                         \
  __asm__ volatile("xor %%ebx, %%ebx\n\txor %%r12d, %%r12d\n\txor %%r13d, %%r13d\n\t" \
                   "xor %%r14d, %%r14d\n\txor %%r15d, %%r15d" ::                       \
                       : "rbx", "r12", "r13", "r14", "r15", "memory")
#define reclaim() ({ CLEAR_SAVED_REGS(); scrub(); alaska_refcount_reclaim(); })
#define collect() ({ CLEAR_SAVED_REGS(); scrub(); alaska_collect_cycles(); })

// An unreferenced object at refcount 0, on the zero-refcount set; its base out,
// hidden as the handle is (a raw pointer into an object on a stack keeps it).
__attribute__((noinline)) static uintptr_t dead_object(volatile uintptr_t *base) {
  void *h = alaska_halloc(32);
  alaska_inc_refcount(h);
  *base = hide(alaska_translate(h));
  alaska_dec_refcount(h);
  return hide(h);
}

TEST_F(Liballocs, ReclaimNotifiesFree) {
  volatile uintptr_t base = 0;
  volatile uintptr_t h = dead_object(&base);
  reclaim();
  EXPECT_TRUE(freed(h));
  EXPECT_EQ(count(FREE, unhide(base)), 1u);
}

// liballocs' free notice takes its locks, and a thread holds one of them while
// the barrier stops it: the GC tells liballocs of its free once the world runs
// again, while the handle still leads to its record, and only then frees it. A
// hang ends the process.
static void notice_hung(int) {
  static const char msg[] = "a barrier hung: the GC waited on liballocs' lock, held by a stopped thread\n";
  (void)!write(STDERR_FILENO, msg, sizeof(msg) - 1);
  _exit(1);
}
// A thread takes the lock and keeps it till it is wanted (g_lock_wanted).
static std::thread g_holder;
static struct sigaction g_old_alarm;
__attribute__((noinline)) static void hold_liballocs_lock(void) {
  std::atomic<bool> held{false};
  g_lock_wanted = false;
  g_holder = std::thread([&held] {
    pthread_mutex_lock(&g_liballocs_lock);
    held = true;
    while (!g_lock_wanted) {
    }
    pthread_mutex_unlock(&g_liballocs_lock);
  });
  while (!held) {
  }
  struct sigaction sa = {};
  sa.sa_handler = notice_hung;
  sigaction(SIGALRM, &sa, &g_old_alarm);
  alarm(10);
}
__attribute__((noinline)) static void let_go_of_liballocs_lock(void) {
  g_lock_wanted = true;
  alarm(0);
  sigaction(SIGALRM, &g_old_alarm, nullptr);
  g_holder.join();
}

TEST_F(Liballocs, ReclaimTellsOfTheFreeOnceTheWorldRuns) {
  volatile uintptr_t base = 0;
  volatile uintptr_t h = dead_object(&base);
  g_notified_stopped = 0;
  g_late_frees = 0;
  g_notice_locks = true;
  hold_liballocs_lock();
  reclaim();
  let_go_of_liballocs_lock();
  g_notice_locks = false;
  EXPECT_TRUE(freed(h));
  const Event *e = find(FREE, unhide(base));
  ASSERT_NE(e, nullptr);
  EXPECT_EQ(count(FREE, unhide(base)), 1u);
  EXPECT_EQ(freed_handle(e), unhide(h));
  EXPECT_EQ(g_notified_stopped.load(), 0);
  EXPECT_EQ(g_late_frees.load(), 0);
}

// The handle is unhidden in this frame only, so it leaves no copy in the test's.
__attribute__((noinline)) static bool kept(volatile uintptr_t *h) { return !freed(*h); }

TEST_F(Liballocs, ManuallyPinnedIsKeptByTheReclaim) {
  volatile uintptr_t base = 0;
  volatile uintptr_t h = dead_object(&base);
  g_held_base = unhide(base);
  reclaim();
  EXPECT_TRUE(kept(&h));
  EXPECT_EQ(count(FREE, unhide(base)), 0u);
  g_held_base = nullptr;  // detached: reclaimable on a later barrier
  reclaim();
  EXPECT_TRUE(freed(h));
  EXPECT_EQ(count(FREE, unhide(base)), 1u);
}

// a <-> b, unreferenced, both cycle candidates; the bases out, hidden.
__attribute__((noinline)) static void dead_cycle(volatile uintptr_t c[2], volatile uintptr_t b[2]) {
  void *x = alaska_halloc(32), *y = alaska_halloc(32);
  ((void **)alaska_translate(x))[0] = y;
  alaska_inc_refcount(y);
  ((void **)alaska_translate(y))[0] = x;
  alaska_inc_refcount(x);
  alaska_inc_refcount(x), alaska_dec_refcount(x);
  alaska_inc_refcount(y), alaska_dec_refcount(y);
  b[0] = hide(alaska_translate(x));
  b[1] = hide(alaska_translate(y));
  c[0] = hide(x);
  c[1] = hide(y);
}

TEST_F(Liballocs, ManuallyPinnedCycleMemberIsARoot) {
  volatile uintptr_t c[2];
  volatile uintptr_t b[2];
  dead_cycle(c, b);
  g_held_base = unhide(b[0]);
  collect();
  reclaim();
  EXPECT_TRUE(kept(&c[0]));
  EXPECT_TRUE(kept(&c[1]));
  g_held_base = nullptr;
  collect();
  reclaim();
  EXPECT_TRUE(freed(c[0]));
  EXPECT_TRUE(freed(c[1]));
  EXPECT_EQ(count(FREE, unhide(b[0])), 1u);
  EXPECT_EQ(count(FREE, unhide(b[1])), 1u);
}
#endif

#if ALASKA_ENABLE_ANCHORAGE
// Compaction moves objects and tells liballocs nothing: an object keeps its
// handle, its bytes and its insert, and liballocs keys its record by the handle.
// The test keeps its handles and bases in malloc'd vectors, which no scan reads,
// and scrubs its dead stack, so the barrier's holds do not keep the pages still.

static constexpr int kCompactObjects = 3000;
static uint64_t compact_word(int i, int k) { return (uint64_t)i * 0x9E3779B97F4A7C15ull + k; }

__attribute__((noinline)) static void compact_setup(void **hs, char **bases) {
  for (int i = 0; i < kCompactObjects; i++) {
    hs[i] = alaska_halloc(40);
    for (int k = 0; k < 5; k++) ((uint64_t *)base_of(hs[i]))[k] = compact_word(i, k);
  }
  for (int i = 1; i < kCompactObjects; i += 2) {
    alaska_hfree(hs[i]);
    hs[i] = nullptr;
  }
  drain();
  for (int i = 0; i < kCompactObjects; i += 2) bases[i] = base_of(hs[i]);
}

__attribute__((noinline)) static int compact_moved(void **hs, char **bases) {
  int moved = 0;
  for (int i = 0; i < kCompactObjects; i += 2) moved += base_of(hs[i]) != bases[i];
  return moved;
}

__attribute__((noinline)) static void compact_scrub(void) {
  volatile char buf[64 * 1024];
  for (size_t i = 0; i < sizeof(buf); i += 8) *(volatile uint64_t *)&buf[i] = 0;
}

TEST_F(Liballocs, CompactionKeepsHandleContentsAndInsert) {
  void **hs = (void **)calloc(kCompactObjects, sizeof(void *));
  char **bases = (char **)calloc(kCompactObjects, sizeof(char *));
  compact_setup(hs, bases);
  size_t from = g_nevents.load();
  compact_scrub();
  // The barrier thread may compact first; either way, something moves.
  int moved = 0;
  for (int round = 0; round < 50 && moved == 0; round++) {
    alaska_compact();
    compact_scrub();
    moved = compact_moved(hs, bases);
  }
  EXPECT_GT(moved, 0);

  size_t to = g_nevents.load();
  for (int i = 0; i < kCompactObjects; i += 2) {
    char *base = base_of(hs[i]);
    for (int k = 0; k < 5; k++) ASSERT_EQ(((uint64_t *)base)[k], compact_word(i, k)) << i;
    if (kReserve) { EXPECT_EQ(*insert_of(base), kInsert) << i; }
    EXPECT_EQ(alaska_handle_for(base), hs[i]) << i;
    EXPECT_EQ(alaska_object_base(base + 8), base) << i;
    // No hook for the move: nothing about the object's old or new base.
    for (size_t e = from; e < to && e < kMaxEvents; e++) {
      ASSERT_NE(g_events[e].base, (void *)bases[i]) << i;
      ASSERT_NE(g_events[e].base, (void *)base) << i;
    }
  }
  for (int i = 0; i < kCompactObjects; i += 2) alaska_hfree(hs[i]);
  drain();
  free(hs);
  free(bases);
}
#endif
