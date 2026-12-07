#include <gtest/gtest.h>
#include <alaska.h>
#include <pthread.h>
#include <sys/mman.h>
#include <stdint.h>
#include <string.h>
#include <atomic>
#include <chrono>
#include <thread>
#include <ucontext.h>
#include <string>
#include <unistd.h>
#include <sys/syscall.h>
#include <vector>
#include "libc_thread.hpp"

// Zero-refcount reclaim and cycle collection through the barrier. These tests are
// not compiled by alaska, so the barrier sees no stackmap roots: every root here is
// found by the conservative scan of stacks, registers and globals. A handle the
// test means to be unreferenced is kept only as its complement (not handle-shaped)
// and the dead stack below the test is scrubbed before each barrier.

#if ALASKA_ENABLE_REFCOUNT
#if ALASKA_ENABLE_CYCLE_COLLECTION

static void **words_of(void *h) { return (void **)alaska_translate(h); }

// The test's own frame must not hold an unreferenced handle across a barrier: keep
// it hidden in a volatile, so the compiler recomputes the handle at each use and
// keeps no copy in a register.
static uintptr_t hide(void *h) { return ~(uintptr_t)h; }
static void *unhide(uintptr_t x) { return (void *)~x; }

// A heap store of `to` into word `i` of `from`, through the store barrier.
static void store(void *from, int i, void *to) {
  words_of(from)[i] = to;
  alaska_inc_refcount(to);
}

// The count goes 1 -> 0: the handle is on the zero-refcount set.
static void make_zero(void *h) {
  alaska_inc_refcount(h);
  alaska_dec_refcount(h);
}

// The count drops to a non-zero value: the handle is a cycle candidate.
static void make_candidate(void *h) {
  alaska_inc_refcount(h);
  alaska_dec_refcount(h);
}

static bool nullcount_has(void *h) {
  size_t n = alaska_nullcount_snapshot(nullptr, 0);
  void **all = (void **)calloc(n + 1, sizeof(void *));
  n = alaska_nullcount_snapshot(all, n + 1);
  bool found = false;
  for (size_t i = 0; i < n; i++)
    if (all[i] == h) found = true;
  free(all);
  return found;
}

// Overwrite the dead stack below the caller and the scratch registers, so no stale
// copy of a handle a returned helper used is found by the next barrier's scan.
__attribute__((noinline)) static void scrub(void) {
  volatile char buf[64 * 1024];
  for (size_t i = 0; i < sizeof(buf); i += 8) *(volatile uint64_t *)&buf[i] = 0;
  __asm__ volatile("xor %%eax, %%eax\n\txor %%ecx, %%ecx\n\txor %%edx, %%edx\n\t"
                   "xor %%esi, %%esi\n\txor %%edi, %%edi\n\txor %%r8d, %%r8d\n\t"
                   "xor %%r9d, %%r9d\n\txor %%r10d, %%r10d\n\txor %%r11d, %%r11d" ::
                       : "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "memory");
}

// Callee-saved registers keep dead values across calls, and a barrier spills and
// scans them: zero them in the test's own frame (the compiler saved the caller's).
#define CLEAR_SAVED_REGS()                                                         \
  __asm__ volatile("xor %%ebx, %%ebx\n\txor %%r12d, %%r12d\n\txor %%r13d, %%r13d\n\t" \
                   "xor %%r14d, %%r14d\n\txor %%r15d, %%r15d" ::                       \
                       : "rbx", "r12", "r13", "r14", "r15", "memory")

#define reclaim() ({ CLEAR_SAVED_REGS(); scrub(); alaska_refcount_reclaim(); })
#define collect() ({ CLEAR_SAVED_REGS(); scrub(); alaska_collect_cycles(); })

// Has the handle been freed (by this thread's barrier or the periodic one)? Only
// valid while nothing allocates its slot again.
static bool freed(uintptr_t hidden) { return !alaska_is_live_handle(unhide(hidden)); }

// Is the slot of `hidden` handed out again by this thread? A slot freed by this
// thread comes back first; one freed by another thread once the local list runs dry.
static bool reused(uintptr_t hidden, size_t size = 32, int tries = 3 * 8192) {
  void *h = unhide(hidden);
  std::vector<void *> fresh;
  bool found = false;
  for (int k = 0; k < tries && !found; k++) {
    void *n = alaska_halloc(size);
    fresh.push_back(n);
    if (n == h) found = true;
  }
  // alaska_hfree only queues: drain, or the other slots popped here would not be
  // free for the next check.
  for (void *n : fresh) alaska_hfree(n);
  alaska_refcount_reclaim();
  return found;
}

// A 32-byte object with a mark in word 3, held by one count: the periodic barrier
// may run at any time, so it stays counted until the test has rooted it as it
// means to. drop() then puts it at 0, on the zero-refcount set.
__attribute__((noinline)) static uintptr_t counted_object(uint64_t mark) {
  void *h = alaska_halloc(32);
  words_of(h)[3] = (void *)mark;
  alaska_inc_refcount(h);
  return hide(h);
}

static void drop(uintptr_t hidden) { alaska_dec_refcount(unhide(hidden)); }

static uint64_t mark_of(uintptr_t hidden) { return (uint64_t)words_of(unhide(hidden))[3]; }

// (a)
TEST(Reclaim, UnreferencedZeroRefcountHandleIsFreed) {
  volatile uintptr_t h = counted_object(0x1111);
  drop(h);  // unreferenced now: the periodic barrier may free it before we do
  reclaim();
  EXPECT_FALSE(nullcount_has(unhide(h)));
  EXPECT_TRUE(freed(h));
  EXPECT_TRUE(reused(h));  // its slot is handed out again
}

// (b)
TEST(Reclaim, HandleInALiveLocalIsKept) {
  void *volatile keep = unhide(counted_object(0x2222));
  drop(hide(keep));
  reclaim();
  void *h = keep;
  EXPECT_TRUE(nullcount_has(h));
  EXPECT_EQ((uint64_t)words_of(h)[3], 0x2222u);
  EXPECT_FALSE(freed(hide(h)));
  EXPECT_EQ((uint64_t)words_of(keep)[3], 0x2222u);
  alaska_hfree(keep);
}

// (c)
static void *volatile g_root;
TEST(Reclaim, HandleInAGlobalIsKept) {
  volatile uintptr_t h = counted_object(0x3333);
  g_root = unhide(h);
  drop(h);
  reclaim();
  EXPECT_TRUE(nullcount_has(unhide(h)));
  EXPECT_EQ(mark_of(h), 0x3333u);
  EXPECT_FALSE(freed(h));
  g_root = nullptr;
  reclaim();
  EXPECT_TRUE(freed(h));
}

// (d)
TEST(Reclaim, HandleOnAnotherThreadsStackIsKeptUntilDropped) {
  std::atomic<uintptr_t> handoff{0};
  std::atomic<int> step{0};
  std::thread t([&] {
    while (handoff == 0) usleep(100);
    void *volatile local = unhide(handoff.load());
    step = 1;
    while (step != 2) usleep(100);
    local = nullptr;
    CLEAR_SAVED_REGS();
    scrub();
    step = 3;
    while (step != 4) usleep(100);
    (void)local;
  });
  volatile uintptr_t h = counted_object(0x4444);
  handoff = h;
  while (step != 1) usleep(100);
  drop(h);
  reclaim();
  EXPECT_TRUE(nullcount_has(unhide(h)));
  EXPECT_EQ(mark_of(h), 0x4444u);
  EXPECT_FALSE(freed(h));
  step = 2;
  while (step != 3) usleep(100);
  reclaim();
  EXPECT_TRUE(freed(h));
  step = 4;
  t.join();
}

// The same on the stack of a thread libc's pthread_create made, which never
// registered with the barrier: it holds the only reference across barriers.
TEST(Reclaim, HandleOnAnUntrackedThreadsStackIsKeptUntilDropped) {
  std::atomic<uintptr_t> handoff{0};
  std::atomic<int> step{0};
  LibcThread t([&] {
    while (handoff == 0) usleep(100);
    void *volatile local = unhide(handoff.load());
    step = 1;
    while (step != 2) usleep(100);
    local = nullptr;
    CLEAR_SAVED_REGS();
    scrub();
    step = 3;
    while (step != 4) usleep(100);
    (void)local;
  });
  ASSERT_TRUE(t.ok());
  volatile uintptr_t h = counted_object(0x4545);
  handoff = h;
  while (step != 1) usleep(100);
  drop(h);
  for (int i = 0; i < 3; i++) reclaim();
  EXPECT_TRUE(nullcount_has(unhide(h)));
  EXPECT_FALSE(freed(h));
  if (!freed(h)) { EXPECT_EQ(mark_of(h), 0x4545u); }
  step = 2;
  while (step != 3) usleep(100);
  reclaim();
  EXPECT_TRUE(freed(h));
  step = 4;
  t.join();
}

// Only a raw pointer into the object, at `offset` from its start, on another
// thread's stack (its handle dead there, as in compiled code past the last use
// of the handle, or runtime code that kept only the translation): the object is
// still in use, so no barrier frees it at 0, until the thread lets go.
template <typename Thread>
static void raw_pointer_on_another_stack_keeps(size_t offset, uint64_t mark) {
  std::atomic<uintptr_t> handoff{0};
  std::atomic<int> step{0};
  Thread t([&] {
    while (handoff == 0) usleep(100);
    volatile uintptr_t raw = (uintptr_t)alaska_translate(unhide(handoff.load())) + offset;
    CLEAR_SAVED_REGS();
    scrub();
    step = 1;
    while (step != 2) usleep(100);
    raw = 0;
    CLEAR_SAVED_REGS();
    scrub();
    step = 3;
    while (step != 4) usleep(100);
    (void)raw;
  });
  volatile uintptr_t h = counted_object(mark);
  handoff = h;
  while (step != 1) usleep(100);
  drop(h);
  for (int i = 0; i < 3; i++) reclaim();
  EXPECT_FALSE(freed(h));
  if (!freed(h)) {
    EXPECT_TRUE(nullcount_has(unhide(h)));
    EXPECT_EQ(mark_of(h), mark);
  }
  step = 2;
  while (step != 3) usleep(100);
  reclaim();
  EXPECT_TRUE(freed(h));
  step = 4;
  t.join();
}

TEST(Reclaim, RawInteriorPointerOnAnotherThreadsStackKeepsItsObject) {
  raw_pointer_on_another_stack_keeps<std::thread>(16, 0x4646);
}

// The same one past the object's end (a loop's end pointer), on a thread that
// never registered: the orchestrator scans its stack.
TEST(Reclaim, RawEndPointerOnAnUntrackedThreadsStackKeepsItsObject) {
  raw_pointer_on_another_stack_keeps<LibcThread>(32, 0x4747);
}

// A registered thread stopped while it runs on a stack of its own making
// (makecontext, as a coroutine library does), outside the stack it registered
// with, holding the only reference to an object at 0, and a raw pointer into
// another: no crash in the scan, and neither is freed (the GC stops, saying why,
// while the thread runs there).
static std::atomic<int> g_co_step{0};
static volatile uintptr_t g_co_handoff[2];
static ucontext_t g_co_main, g_co_ctx;

static void co_body(void) {
  void *volatile held = unhide(g_co_handoff[0]);
  volatile uintptr_t raw = (uintptr_t)alaska_translate(unhide(g_co_handoff[1])) + 8;
  g_co_step = 1;
  while (g_co_step != 2) usleep(100);
  held = nullptr;
  raw = 0;
  (void)held;
  (void)raw;
  swapcontext(&g_co_ctx, &g_co_main);
}

TEST(Reclaim, AThreadOnAStackOfItsOwnMakingIsNotScannedPastIt) {
  static int runs = 0;
  if (runs++) {
    GTEST_SKIP() << "each cause is said once a process: the first run says it";
  }
  constexpr size_t kSize = 256 * 1024;
  char *stack = (char *)mmap(nullptr, kSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
                             -1, 0);
  ASSERT_NE(stack, MAP_FAILED);
  volatile uintptr_t a = counted_object(0x4848), b = counted_object(0x4949);
  g_co_handoff[0] = a;
  g_co_handoff[1] = b;
  g_co_step = 0;
  std::atomic<long> tid{0};
  testing::internal::CaptureStderr();
  std::thread t([&] {
    tid = syscall(SYS_gettid);
    getcontext(&g_co_ctx);
    g_co_ctx.uc_stack.ss_sp = stack;
    g_co_ctx.uc_stack.ss_size = kSize;
    g_co_ctx.uc_link = &g_co_main;
    makecontext(&g_co_ctx, co_body, 0);
    swapcontext(&g_co_main, &g_co_ctx);
    CLEAR_SAVED_REGS();
    scrub();
    g_co_step = 3;
    while (g_co_step != 4) usleep(100);
  });
  while (g_co_step != 1) usleep(100);
  drop(a);
  drop(b);
  for (int i = 0; i < 3; i++) reclaim();
  EXPECT_FALSE(freed(a));
  EXPECT_FALSE(freed(b));
  if (!freed(a)) { EXPECT_EQ(mark_of(a), 0x4848u); }
  if (!freed(b)) { EXPECT_EQ(mark_of(b), 0x4949u); }
  g_co_step = 2;
  while (g_co_step != 3) usleep(100);
  reclaim();  // back on its own stack: scanned again
  EXPECT_TRUE(freed(a));
  EXPECT_TRUE(freed(b));
  g_co_step = 4;
  t.join();
  munmap(stack, kSize);
  std::string err = testing::internal::GetCapturedStderr();
  std::string named =
      "thread " + std::to_string(tid.load()) + " runs on a stack alaska did not record ";
  EXPECT_NE(err.find(named + "(its stack pointer is outside the stack it registered with"),
      std::string::npos)
      << err;
}

// A registered thread on a stack of the program's own whose top is not 64-byte
// aligned, beside threads libc made: the latter's stack tops are still found
// within their stacks, so the GC still runs. (The odd stack once raised the
// distance kept for glibc's stack blocks; then every libc-made thread's top lay a
// page past its stack, in the next one's guard page, and the GC stopped for good.)
static void *wait_for_ten(void *arg) {
  auto *step = (std::atomic<int> *)arg;
  (*step)++;
  while (*step != 10) usleep(100);
  return nullptr;
}

TEST(Reclaim, AnOddlyPlacedStackDoesNotStopTheGC) {
  constexpr size_t kSize = 1 << 20;
  char *mem = (char *)mmap(nullptr, kSize + 4096, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  ASSERT_NE(mem, MAP_FAILED);
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  ASSERT_EQ(pthread_attr_setstack(&attr, mem, kSize + 24), 0);
  std::atomic<int> step{0};
  pthread_t odd;
  ASSERT_EQ(pthread_create(&odd, &attr, wait_for_ten, &step), 0);  // the wrapper's
  LibcThread above([&] { wait_for_ten(&step); });
  LibcThread t([&] { wait_for_ten(&step); });
  ASSERT_TRUE(above.ok() && t.ok());
  while (step != 3) usleep(100);
  volatile uintptr_t h = counted_object(0x5a5a);
  drop(h);
  reclaim();
  EXPECT_TRUE(freed(h));
  step = 10;
  pthread_join(odd, nullptr);
  above.join();
  t.join();
  pthread_attr_destroy(&attr);
  munmap(mem, kSize + 4096);
}

// An unreferenced a <-> b and a self-cycle s.
__attribute__((noinline)) static void garbage_cycles(volatile uintptr_t out[3]) {
  void *a = alaska_halloc(32), *b = alaska_halloc(32), *s = alaska_halloc(32);
  store(a, 0, b);
  store(b, 0, a);
  store(s, 1, s);
  for (void *h : {a, b, s}) make_candidate(h);
  out[0] = hide(a);
  out[1] = hide(b);
  out[2] = hide(s);
}

// (e)
TEST(Reclaim, GarbageCyclesAreFreed) {
  volatile uintptr_t c[3];
  unsigned long before = alaska_cycles_collected();
  garbage_cycles(c);
  collect();
  EXPECT_GE(alaska_cycles_collected(), before + 3);
  for (int i = 0; i < (int)(sizeof(c) / sizeof(c[0])); i++) EXPECT_TRUE(freed(c[i])) << i;
}

__attribute__((noinline)) static void *cycle_held_by_a(volatile uintptr_t *b_out) {
  void *a = alaska_halloc(32), *b = alaska_halloc(32);
  store(a, 0, b);
  store(b, 0, a);
  make_candidate(a);
  make_candidate(b);
  *b_out = hide(b);
  return a;
}

// (f) a <-> b, a only on the stack: the collector must see the stack root, or it
// proves the whole cycle garbage and the reclaim frees b under a.
__attribute__((noinline)) static void check_cycle_held_by_a(volatile uintptr_t *ha,
    volatile uintptr_t *hb) {
  void *volatile a = cycle_held_by_a(hb);
  collect();
  reclaim();
  EXPECT_EQ(words_of(a)[0], unhide(*hb));
  EXPECT_EQ(words_of(unhide(*hb))[0], (void *)a);
  EXPECT_EQ(alaska_get_refcount(a), 1ul);
  EXPECT_EQ(alaska_get_refcount(unhide(*hb)), 1ul);
  EXPECT_FALSE(freed(*hb));
  EXPECT_FALSE(freed(hide(a)));
  EXPECT_EQ(words_of(a)[0], unhide(*hb));
  *ha = hide(a);
}

TEST(Reclaim, CycleHeldOnlyByAStackLocalIsKept) {
  volatile uintptr_t a, b;
  check_cycle_held_by_a(&a, &b);
  // Dropped from the stack (the helper's frame is gone), the cycle is garbage. No
  // count changed: a stayed a candidate since the collection that kept it.
  collect();
  EXPECT_TRUE(freed(a));
  EXPECT_TRUE(freed(b));
}

__attribute__((noinline)) static void cycle_holding(void *live, volatile uintptr_t out[2]) {
  void *a = alaska_halloc(32), *b = alaska_halloc(32);
  store(a, 0, b);
  store(b, 0, a);
  store(b, 1, live);
  make_candidate(a);
  make_candidate(b);
  out[0] = hide(a);
  out[1] = hide(b);
}

// (g) The collector already took a garbage member's edge to a live object: freeing
// the member must not take it again.
TEST(Reclaim, GarbageCycleDropsItsEdgeToALiveObjectOnce) {
  void *volatile live = alaska_halloc(32);
  alaska_inc_refcount(live);  // one outside count
  volatile uintptr_t c[2];
  cycle_holding(live, c);
  EXPECT_EQ(alaska_get_refcount(live), 2ul);
  collect();
  reclaim();
  for (int i = 0; i < (int)(sizeof(c) / sizeof(c[0])); i++) EXPECT_TRUE(freed(c[i])) << i;
  EXPECT_EQ(alaska_get_refcount(live), 1ul);
  EXPECT_FALSE(nullcount_has(live));
  alaska_dec_refcount(live);
  alaska_hfree(live);
}

__attribute__((noinline)) static uintptr_t parent_of(void *child) {
  void *p = alaska_halloc(32);
  store(p, 0, child);
  make_zero(p);
  return hide(p);
}

// (h) A plain zero-refcount parent is freed with its children dropped exactly once.
TEST(Reclaim, ZeroRefcountParentDropsItsChildOnce) {
  void *volatile child = alaska_halloc(32);
  alaska_inc_refcount(child);  // one outside count
  volatile uintptr_t p = parent_of(child);
  EXPECT_EQ(alaska_get_refcount(child), 2ul);
  reclaim();
  EXPECT_TRUE(freed(p));
  EXPECT_EQ(alaska_get_refcount(child), 1ul);
  alaska_dec_refcount(child);
  alaska_hfree(child);
}

__attribute__((noinline)) static void parent_and_child(volatile uintptr_t out[2]) {
  void *c = alaska_halloc(32);
  out[0] = parent_of(c);
  out[1] = hide(c);
}

TEST(Reclaim, ZeroRefcountChainIsFreed) {
  volatile uintptr_t pc[2];
  parent_and_child(pc);
  reclaim();
  if (nullcount_has(unhide(pc[1]))) reclaim();  // the child, if not the same pass
  EXPECT_TRUE(freed(pc[0]));
  EXPECT_TRUE(freed(pc[1]));
}

// (i) a and b are a cycle that b also has an outside count on, which drops; then
// another thread frees a, which waits in that thread's deferred queue with its dec
// of b recorded. The barrier must drain the queue before it collects: a is freed by
// the drain, b drops to zero and is freed by the reclaim, each exactly once, and
// no cycle is found. (Collected first, a still reads live: a <-> b is proven
// garbage, and the drain later replays a's dec onto b's freed slot.)
TEST(Reclaim, AnotherThreadsDeferredFreesDrainBeforeTheCollection) {
  // Leftovers of other tests would count as cycles found: collect them first.
  for (int i = 0; i < 20; i++)
    if (collect() + reclaim() == 0 && alaska_cycle_candidate_count() == 0) break;
  unsigned long found = alaska_cycles_collected();
  std::atomic<int> step{0};
  volatile uintptr_t ha = 0, hb = 0;
  int seen_a = 0, seen_b = 0;
  std::thread t([&] {
    void *a = alaska_halloc(32), *b = alaska_halloc(32);
    store(a, 0, b);
    store(b, 0, a);
    alaska_inc_refcount(b);
    alaska_dec_refcount(b);
    ha = hide(a);
    hb = hide(b);
    alaska_hfree(a);
    a = b = nullptr;
    CLEAR_SAVED_REGS();
    scrub();
    step = 1;
    while (step != 2) usleep(100);
    // The slots come back once each: a second free would hand one out twice.
    std::vector<void *> fresh;
    for (int k = 0; k < 3 * 8192; k++) fresh.push_back(alaska_halloc(32));
    for (void *n : fresh) {
      if (n == unhide(ha)) seen_a++;
      if (n == unhide(hb)) seen_b++;
    }
    for (void *n : fresh) alaska_hfree(n);
  });
  while (step != 1) usleep(100);
  EXPECT_EQ(collect(), 0ul);
  reclaim();
  EXPECT_EQ(alaska_cycles_collected(), found);  // nor by the periodic barrier
  EXPECT_TRUE(freed(ha));
  EXPECT_TRUE(freed(hb));
  step = 2;
  t.join();
  EXPECT_EQ(seen_a, 1);
  EXPECT_EQ(seen_b, 1);
}

// (j)
TEST(Reclaim, PinnedZeroRefcountHandleIsKept) {
  volatile uintptr_t h = counted_object(0x5555);
  alaska_pin(unhide(h));
  drop(h);
  reclaim();
  EXPECT_TRUE(nullcount_has(unhide(h)));
  EXPECT_EQ(mark_of(h), 0x5555u);
  EXPECT_FALSE(freed(h));
  alaska_unpin(unhide(h));
  reclaim();
  EXPECT_TRUE(freed(h));
}

// (k) Threads build and drop a shared graph through the C API while the barrier
// thread and a collecting thread reclaim under them. Every object is tagged with its
// own handle; a freed or recycled object that is still reachable shows a wrong tag.
namespace stress {
  constexpr int kSlots = 128;
  constexpr int kWords = 6;  // 0: tag, 1: ~tag, 2..5: children
  void *volatile slots[kSlots];  // each holds a counted reference
  std::atomic<bool> stop{false};
  std::atomic<long> bad{0};
  std::vector<void *> made[4];  // every object each mutator made (malloc'd: no root)

  uint64_t tag_of(void *h) { return ((uintptr_t)h * 0x9E3779B97F4A7C15ull) >> 1; }

  bool intact(void *h) {
    if (!alaska_is_handle(h)) return false;
    void **w = words_of(h);
    uint64_t t = tag_of(h);
    return (uint64_t)w[0] == t && (uint64_t)w[1] == ~t;
  }

  // Swap `n` into slot i (n's count already includes this slot's reference).
  void put(int i, void *n) {
    void *old = __atomic_exchange_n((void **)&slots[i], n, __ATOMIC_ACQ_REL);
    if (old) alaska_dec_refcount(old);
  }

  // Take a counted reference to what slot i holds (a raced-away old value may be on
  // the zero-refcount set; this thread holds it, so no barrier frees it).
  void *get(int i) {
    void *h = __atomic_load_n((void **)&slots[i], __ATOMIC_ACQUIRE);
    if (h) alaska_inc_refcount(h);
    return h;
  }

  void mutator(int id, unsigned seed) {
    for (int iter = 0; iter < 20000 && !stop.load(std::memory_order_relaxed); iter++) {
      void *n = alaska_halloc(kWords * sizeof(void *));
      made[id].push_back(n);
      void **w = words_of(n);
      w[0] = (void *)tag_of(n);
      w[1] = (void *)~tag_of(n);
      for (int k = 2; k < kWords; k++) {
        seed = seed * 1103515245 + 12345;
        void *c = (seed >> 16) % 3 == 0 ? n : get((seed >> 8) % kSlots);
        if (c == n) alaska_inc_refcount(n);
        if (c && !intact(c)) bad++;
        w[k] = c;
      }
      // Once published, n can lose its last count to another thread and be freed
      // unless this frame holds the handle (compiled code keeps it pinned while a
      // raw pointer into it is live): read it again through the handle.
      void *volatile held = n;
      alaska_inc_refcount(n);
      put((seed >> 4) % kSlots, n);
      for (int k = 2; k < kWords; k++) {
        void *c = words_of(held)[k];
        if (c && !intact(c)) bad++;
      }
    }
  }
}  // namespace stress

__attribute__((noinline)) static void check_and_drop_graph(void) {
  using namespace stress;
  for (int i = 0; i < kSlots; i++) {
    void *h = slots[i];
    if (!h) continue;
    EXPECT_TRUE(intact(h));
    void **w = words_of(h);
    for (int k = 2; k < kWords; k++)
      if (w[k]) { EXPECT_TRUE(intact(w[k])); }
  }
  for (int i = 0; i < kSlots; i++) put(i, nullptr);
}

// How many of the objects the mutators made are still there? (A slot made twice
// counts twice; any count but 0 is a leak.)
__attribute__((noinline)) static size_t graph_left(void) {
  size_t left = 0;
  for (auto &v : stress::made)
    for (void *h : v)
      if (alaska_is_live_handle(h) && stress::intact(h)) left++;
  return left;
}

TEST(Reclaim, ConcurrentGraphSurvivesTheBarrier) {
  using namespace stress;
  stop = false, bad = 0;  // --gtest_repeat
  for (auto &v : made) v.clear();
  std::vector<std::thread> ts;
  for (int i = 0; i < 4; i++) ts.emplace_back(mutator, i, 17 + i);
  std::thread collector([] {
    while (!stop.load()) {
      alaska_collect_cycles();
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  });
  // sleep_for resumes after the barrier's signal; a bare usleep would return early.
  std::this_thread::sleep_for(std::chrono::milliseconds(1500));
  stop = true;
  for (auto &t : ts) t.join();
  collector.join();
  EXPECT_EQ(bad.load(), 0);
  check_and_drop_graph();
  // Everything is garbage now: with exact counts it all goes, cycles included. A
  // stale stack word may hold an object for a round, so give it a few.
  for (int i = 0; i < 10 && graph_left() > 0; i++) {
    collect();
    reclaim();
  }
  EXPECT_EQ(graph_left(), 0u);
}

#if ALASKA_ENABLE_DEFER_RC
// At 0 and on the zero-refcount set, as a decrement to 0 leaves it, then counted
// by an increment that only reaches this thread's log.
__attribute__((noinline)) static uintptr_t counted_in_the_log(void) {
  void *h = alaska_halloc(32);
  alaska_nullcount_add(h);
  alaska_inc_refcount(h);
  return hide(h);
}

// The barrier applies every logged increment before the reclaim reads a count.
TEST(DeferRC, DrainBeforeReclaim) {
  volatile uintptr_t h = counted_in_the_log();
  reclaim();
  ASSERT_FALSE(freed(h));
  EXPECT_FALSE(nullcount_has(unhide(h)));
  EXPECT_EQ(alaska_get_refcount(unhide(h)), 1ul);
  alaska_dec_refcount(unhide(h));
  alaska_hfree(unhide(h));
}

// a <-> b, whose last outside reference is dropped before its increment leaves the
// log: the decrement takes a to 0 instead of making it a cycle candidate.
__attribute__((noinline)) static void cycle_dropped_before_its_count(volatile uintptr_t out[2]) {
  void *a = alaska_halloc(32), *b = alaska_halloc(32);
  store(a, 0, b);
  store(b, 0, a);
  (void)alaska_get_refcount(a);  // applies this thread's log: a and b at 1
  alaska_inc_refcount(a);        // a local reference, logged
  alaska_dec_refcount(a);        // dropped: a at 0
  out[0] = hide(a), out[1] = hide(b);
}

// The drain makes a a candidate once its increment lifts it off 0.
TEST(DeferRC, CycleDroppedBeforeItsIncrementIsCollected) {
  volatile uintptr_t c[2];
  cycle_dropped_before_its_count(c);
  collect();
  EXPECT_TRUE(freed(c[0]));
  EXPECT_TRUE(freed(c[1]));
}
#endif

#else

TEST(Reclaim, WithoutCollectionNothingIsReclaimed) {
  void *h = alaska_halloc(32);
  alaska_inc_refcount(h);
  alaska_dec_refcount(h);
  EXPECT_EQ(alaska_refcount_reclaim(), 0ul);
  EXPECT_EQ(alaska_get_refcount(h), 0ul);
  alaska_hfree(h);
}

#endif
#endif
