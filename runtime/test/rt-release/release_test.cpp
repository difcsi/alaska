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

// alaska with a liballocs that has the release hand-off: alaska's hold on an
// object is one lifetime policy (A) among others, alaska lets go of it on the
// program's free and in the GC (__liballocs_alaska_release), and liballocs frees
// the object (alaska_liballocs_free) once no policy holds it. liballocs is faked
// here: each object's policy mask is kept in a lock-free table, keyed as
// liballocs keys its records (the handle, or a raw object's base), since the
// release hook runs with the world stopped. A binary of its own: which hooks
// resolve is decided at load, for every test in it.

static constexpr unsigned kA = 1u << 1;  // alaska's policy (liballocs' first GC id)
static constexpr unsigned kM = 1u << 0;  // the manual policy
static constexpr unsigned kP = 1u << 2;  // a client's policy

struct Entry {
  std::atomic<uintptr_t> key;
  std::atomic<unsigned> mask;
};
static constexpr size_t kEntries = 1 << 16;
static Entry g_table[kEntries];

// Complemented: the table is a global, which the GC's scan reads for handles.
static uintptr_t key_of(void *base) {
  void *h = alaska_handle_for(base);
  return ~(uintptr_t)(h != nullptr ? h : base);
}

// The entry for `base`, made if `make`. Keys are never removed: a handle freed
// and allocated again finds its entry again.
static Entry *entry(void *base, bool make) {
  uintptr_t k = key_of(base);
  size_t i = (k * 0x9E3779B97F4A7C15ull) >> 48;
  for (size_t n = 0; n < kEntries; n++, i = (i + 1) % kEntries) {
    uintptr_t cur = g_table[i].key.load();
    if (cur == k) return &g_table[i];
    if (cur == 0) {
      if (!make) return nullptr;
      if (g_table[i].key.compare_exchange_strong(cur, k) || cur == k) return &g_table[i];
    }
  }
  return nullptr;
}

// What liballocs was asked and did, counted. Its hooks may run with the world
// stopped: atomics only.
static std::atomic<int> g_frees{0};     // alaska_liballocs_free calls that freed
static std::atomic<int> g_notified{0};  // __liballocs_notify_alaska_free calls
static std::atomic<unsigned long> g_last_how{0};
static std::atomic<int> g_released{0};  // __liballocs_alaska_release calls
// The program's releases (on a mutator) note whether the handle was still on the
// zero-refcount set when liballocs was asked.
static std::atomic<int> g_on_set_at_release{0};
static bool nullcount_has(void *h);

extern "C" void __liballocs_notify_alaska_alloc(void *base, unsigned long) {
  entry(base, true)->mask = kA;
}
// liballocs' free notice takes its locks, which a thread stopped by a barrier may
// hold: with g_notice_locks, this one takes g_liballocs_lock. Its holder lets go
// once g_lock_wanted: a notice given with the world running, or the test's
// reclaim returned. One given with the world stopped waits for good.
static bool g_notice_locks = false;
static pthread_mutex_t g_liballocs_lock = PTHREAD_MUTEX_INITIALIZER;
static std::atomic<bool> g_lock_wanted{false};
static std::atomic<int> g_notified_stopped{0};  // notices given with the world stopped
extern "C" void __liballocs_notify_alaska_free(void *) {
  if (g_notice_locks) {
    if (!alaska_world_stopped_by_me()) g_lock_wanted = true;
    pthread_mutex_lock(&g_liballocs_lock);
    pthread_mutex_unlock(&g_liballocs_lock);
  }
  if (alaska_world_stopped_by_me()) g_notified_stopped++;
  g_notified++;
}
extern "C" void __liballocs_notify_alaska_realloc(void *, void *, unsigned long) {}

static int hand_over(Entry *e, void *base, unsigned long how) {
  if (alaska_liballocs_free(base, how) == 1) {
    g_frees++;
    g_last_how = how;
    return 1;
  }
  e->mask.fetch_or(kA);
  return 0;
}

// With g_forget, liballocs has forgotten every object: "not ours to say".
static bool g_forget = false;
static std::atomic<unsigned long> g_forget_how{0};

extern "C" int __liballocs_alaska_release(void *base, unsigned long how) {
  g_released++;
  if (g_forget) {
    g_forget_how = how;
    return -1;
  }
  if (how & ALASKA_REL_PROGRAM) {
    void *h = alaska_handle_for(base);
    if (h != nullptr && nullcount_has(h)) g_on_set_at_release++;
  }
  Entry *e = entry(base, false);
  if (e == nullptr) return -1;
  if (how & ALASKA_REL_IF_LAST) {
    unsigned a = kA;
    if (!e->mask.compare_exchange_strong(a, 0)) return 0;
  } else if (e->mask.fetch_and(~kA) != kA) {
    return 0;
  }
  return hand_over(e, base, how);
}

extern "C" int __liballocs_alaska_held_by_others(void *base) {
  Entry *e = entry(base, false);
  return e != nullptr && (e->mask.load() & ~kA) != 0;
}

// A client attaches and detaches its policy, as __liballocs_*_lifetime_policy do.
static void attach(void *base, unsigned p) { entry(base, false)->mask.fetch_or(p); }
static void detach(void *base, unsigned p) {
  Entry *e = entry(base, false);
  if (e->mask.fetch_and(~p) == p) hand_over(e, base, 0);
}
static unsigned mask(void *base) { return entry(base, false)->mask.load(); }

static char *base_of(void *p) { return (char *)alaska_translate(p); }

static bool nullcount_has(void *h) {
#if ALASKA_ENABLE_CYCLE_COLLECTION
  size_t n = alaska_nullcount_snapshot(nullptr, 0);
  void **all = (void **)calloc(n + 1, sizeof(void *));
  n = alaska_nullcount_snapshot(all, n + 1);
  bool found = false;
  for (size_t i = 0; i < n; i++)
    if (all[i] == h) found = true;
  free(all);
  return found;
#else
  (void)h;
  return false;
#endif
}

// A refcount build queues the program's frees; a barrier drains the queues.
static void drain(void) {
#if ALASKA_ENABLE_REFCOUNT
  alaska_refcount_reclaim();
#endif
}

class Release : public ::testing::Test {
 public:
  void SetUp() override {
    g_frees = 0;
    g_notified = 0;
    g_released = 0;
    g_on_set_at_release = 0;
    g_notified_stopped = 0;
  }
};

// The program's free of a raw object, which nothing else holds: freed at once.
TEST_F(Release, ProgramFreeOfARawObjectFreesItAtOnce) {
  for (size_t sz : {(size_t)8192, (size_t)1 << 20}) {
    g_frees = 0;
    void *p = alaska_halloc(sz);
    ASSERT_EQ(alaska_handle_for(p), nullptr) << sz;
    EXPECT_EQ(mask(p), kA) << sz;
    alaska_hfree(p);
    EXPECT_EQ(g_frees.load(), 1) << sz;
    EXPECT_EQ(g_last_how.load(), ALASKA_REL_PROGRAM) << sz;
    EXPECT_EQ(alaska_object_base(p), nullptr) << sz;
    EXPECT_EQ(g_notified.load(), 0) << sz;  // liballocs forgot it itself
  }
}

// A client's policy keeps a raw object the program freed, until it detaches.
TEST_F(Release, ARawObjectAClientHoldsIsFreedAtItsDetach) {
  void *p = alaska_halloc(8192);
  attach(p, kP);
  alaska_hfree(p);
  EXPECT_EQ(g_frees.load(), 0);
  EXPECT_EQ(alaska_object_base(p), p);
  EXPECT_EQ(mask(p), kP);
  drain();
  EXPECT_EQ(alaska_object_base(p), p);
  detach(p, kP);
  EXPECT_EQ(g_frees.load(), 1);
  EXPECT_EQ(g_last_how.load(), 0ul);
  EXPECT_EQ(alaska_object_base(p), nullptr);
}

#if ALASKA_ENABLE_REFCOUNT
// A handle nothing references, freed by the program: freed (after the drain).
TEST_F(Release, ProgramFreeOfAnUnreferencedHandleFreesIt) {
  void *h = alaska_halloc(40);
  char *base = base_of(h);
  ASSERT_EQ(alaska_handle_for(base), h);
  alaska_hfree(h);
  EXPECT_EQ(g_frees.load(), 1);
  EXPECT_EQ(g_last_how.load(), ALASKA_REL_PROGRAM);
  drain();
  EXPECT_EQ(alaska_liballocs_backing_base(h), nullptr);
  EXPECT_EQ(g_frees.load(), 1);
  EXPECT_EQ(g_notified.load(), 0);
}

TEST_F(Release, ReallocToZeroOfAHandleIsTheProgramsFree) {
  void *h = alaska_halloc(40);
  EXPECT_EQ(alaska_hrealloc(h, 0), nullptr);
  EXPECT_EQ(g_frees.load(), 1);
  EXPECT_EQ(g_last_how.load(), ALASKA_REL_PROGRAM);
}

// The program's free drops alaska's policy only: a manual pin or a client's
// policy keeps the handle until that one is detached.
TEST_F(Release, AHandleAnotherPolicyHoldsIsFreedAtItsDetach) {
  for (unsigned p : {kM, kP}) {
    g_frees = 0;
    void *h = alaska_halloc(40);
    char *base = base_of(h);
    alaska_pin(h);  // the test keeps the base: nothing may move it
    attach(base, p);
    alaska_hfree(h);
    EXPECT_EQ(g_frees.load(), 0) << p;
    EXPECT_EQ(mask(base), p) << p;
    drain();
    drain();
    EXPECT_NE(alaska_liballocs_backing_base(h), nullptr) << p;
    detach(base, p);
    alaska_unpin(h);
    EXPECT_EQ(g_frees.load(), 1) << p;
    drain();
    EXPECT_EQ(alaska_liballocs_backing_base(h), nullptr) << p;
  }
}
#else
// Without counts alaska cannot tell whether a handle the program frees is still
// referenced (a client such as pycallocs counts its hold on a handle, and has no
// count here): it keeps it, as before the hand-off.
TEST_F(Release, WithoutCountsAHandleTheProgramFreesIsKept) {
  void *h = alaska_halloc(40), *k = alaska_halloc(40);
  char *base = base_of(h);
  alaska_hfree(h);
  alaska_hfree(k);
  EXPECT_EQ(g_released.load(), 0);
  EXPECT_EQ(g_frees.load(), 0);
  EXPECT_EQ(alaska_liballocs_backing_base(h), base);
  EXPECT_EQ(mask(base), kA);
}
#endif

TEST_F(Release, ReallocToZeroOfARawObjectIsTheProgramsFree) {
  void *p = alaska_halloc(8192);
  EXPECT_EQ(alaska_hrealloc(p, 0), nullptr);
  EXPECT_EQ(g_frees.load(), 1);
  EXPECT_EQ(alaska_object_base(p), nullptr);
}

// Freeing twice is the program's error, as in C; the second free finds alaska's
// policy gone and does nothing more while another policy holds the object.
TEST_F(Release, ASecondProgramFreeOfAHeldObjectDoesNothing) {
  void *p = alaska_halloc(8192);
  attach(p, kP);
  alaska_hfree(p);
  alaska_hfree(p);
  EXPECT_EQ(g_frees.load(), 0);
  EXPECT_EQ(alaska_object_base(p), p);
  detach(p, kP);
  EXPECT_EQ(g_frees.load(), 1);
}

// A pointer from glibc's malloc is not alaska's, nor liballocs' to release: it
// goes to glibc's free, as before.
TEST_F(Release, ProgramFreeOfAForeignPointerIsGlibcs) {
  void *p = malloc(64);
  memset(p, 1, 64);
  alaska_hfree(p);
  EXPECT_EQ(g_released.load(), 0);
  EXPECT_EQ(g_frees.load(), 0);
}

// Spawn this binary again, listing its tests, and return its stderr: what the
// runtime says at load.
static std::string load_messages(const char *filter = nullptr) {
  int fds[2];
  if (pipe(fds) != 0) return "pipe failed";
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_adddup2(&fa, fds[1], 2);
  posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
  posix_spawn_file_actions_addclose(&fa, fds[0]);
  char self[] = "/proc/self/exe", list[] = "--gtest_list_tests";
  std::string f = filter ? std::string("--gtest_filter=") + filter : "";
  char *argv[] = {self, filter ? &f[0] : list, nullptr};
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

TEST_F(Release, NoWarningWithTheReleaseHook) {
  std::string err = load_messages();
  EXPECT_EQ(err.find("__liballocs_alaska_release"), std::string::npos) << err;
#if ALASKA_ENABLE_REFCOUNT
  err = load_messages("Release.ProgramFreeOfAnUnreferencedHandleFreesIt");
  EXPECT_EQ(err.find("alaska:"), std::string::npos) << err;
#else
  // The kept handles are said once.
  err = load_messages("Release.WithoutCountsAHandleTheProgramFreesIsKept");
  const char *msg = "alaska: this runtime keeps no reference counts";
  size_t at = err.find(msg);
  EXPECT_NE(at, std::string::npos) << err;
  if (at != std::string::npos) { EXPECT_EQ(err.find(msg, at + 1), std::string::npos) << err; }
#endif
}

#if ALASKA_ENABLE_REFCOUNT && ALASKA_ENABLE_CYCLE_COLLECTION
// As in reclaim_test.cpp: an unreferenced handle, and its object's base, are kept
// only as their complements (a raw pointer into an object on a stack keeps it as
// a handle does), and dead stack and registers are scrubbed before each barrier.
static uintptr_t hide(void *h) { return ~(uintptr_t)h; }
static void *unhide(uintptr_t x) { return (void *)~x; }
static bool freed(uintptr_t hidden) { return !alaska_is_live_handle(unhide(hidden)); }
__attribute__((noinline)) static bool kept(volatile uintptr_t *h) { return !freed(*h); }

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

// Unreferenced, at refcount 0, on the zero-refcount set; pinned, so its base
// (out) stays put until `release_pin`.
__attribute__((noinline)) static uintptr_t dead_object(volatile uintptr_t *base) {
  void *h = alaska_halloc(32);
  alaska_pin(h);
  alaska_inc_refcount(h);
  alaska_dec_refcount(h);
  *base = hide(alaska_translate(h));
  return hide(h);
}
__attribute__((noinline)) static void release_pin(volatile uintptr_t *h) { alaska_unpin(unhide(*h)); }
// After the unpin compaction may move the object: its base is asked afresh.
__attribute__((noinline)) static void detach_h(volatile uintptr_t *h, unsigned p) {
  detach(alaska_translate(unhide(*h)), p);
}
__attribute__((noinline)) static unsigned mask_h(volatile uintptr_t *h) {
  return mask(alaska_translate(unhide(*h)));
}

// The GC releases alaska's policy in the barrier and liballocs frees the handle
// in the same call, once; liballocs is not told of a free besides.
TEST_F(Release, TheGCsReleaseFreesOnceInTheBarrier) {
  volatile uintptr_t base = 0;
  volatile uintptr_t h = dead_object(&base);
  release_pin(&h);
  reclaim();
  EXPECT_TRUE(freed(h));
  EXPECT_EQ(g_frees.load(), 1);
  EXPECT_EQ(g_last_how.load(), ALASKA_REL_IF_LAST | ALASKA_REL_BARRIER);
  reclaim();
  EXPECT_EQ(g_frees.load(), 1);
  EXPECT_EQ(g_notified.load(), 0);
}

// liballocs answers that it has forgotten a dead handle (it took no lock to: the
// release says the world is stopped): the GC frees it and tells liballocs nothing
// more, as its free notice takes locks. A thread holds one of them while the
// barrier stops it; a hang ends the process.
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

TEST_F(Release, AForgottenHandleIsFreedWithoutLiballocsLocks) {
  volatile uintptr_t base = 0;
  volatile uintptr_t h = dead_object(&base);
  g_notice_locks = true;
  g_forget = true;
  hold_liballocs_lock();
  release_pin(&h);
  reclaim();
  let_go_of_liballocs_lock();
  g_forget = false;
  g_notice_locks = false;
  EXPECT_TRUE(freed(h));
  EXPECT_EQ(g_frees.load(), 0);
  EXPECT_EQ(g_notified.load(), 0);
  EXPECT_EQ(g_notified_stopped.load(), 0);
  EXPECT_NE(g_forget_how.load() & ALASKA_REL_BARRIER, 0ul);
}

// Another policy holds a dead handle: the GC keeps it, on the zero-refcount set,
// and frees it at a barrier after that policy is detached.
// One policy per test: a handle freed in one round can be the next round's
// (slots are reused), and a copy of it left in the test's frame would hold it.
static void held_dead_handle_is_freed_after_the_hold_goes(unsigned p) {
  volatile uintptr_t base = 0;
  volatile uintptr_t h = dead_object(&base);
  attach(unhide(base), p);
  release_pin(&h);
  reclaim();
  reclaim();
  EXPECT_TRUE(kept(&h));
  EXPECT_EQ(alaska_nullcount_map_size() > 0, true);
  EXPECT_EQ(mask_h(&h), kA | p);
  detach_h(&h, p);  // alaska's policy is left: nothing freed yet
  EXPECT_EQ(g_frees.load(), 0);
  reclaim();
  EXPECT_TRUE(freed(h));
  EXPECT_EQ(g_frees.load(), 1);
}

TEST_F(Release, AManuallyPinnedDeadHandleIsFreedAfterTheDetach) {
  held_dead_handle_is_freed_after_the_hold_goes(kM);
}

TEST_F(Release, AClientHeldDeadHandleIsFreedAfterTheDetach) {
  held_dead_handle_is_freed_after_the_hold_goes(kP);
}

// The program frees an unreferenced handle another policy holds: it leaves the
// GC's sets before liballocs is asked, since the holder's detach may free it on
// another thread right after, and its slot be another object's.
__attribute__((noinline)) static uintptr_t zero_held(volatile uintptr_t *base) {
  void *h = alaska_halloc(32);
  alaska_pin(h);
  alaska_inc_refcount(h);
  alaska_dec_refcount(h);  // on the zero-refcount set
  *base = hide(alaska_translate(h));
  attach(unhide(*base), kP);
  return hide(h);
}

TEST_F(Release, AHeldHandleLeavesTheGCBeforeItIsReleased) {
  volatile uintptr_t base = 0;
  volatile uintptr_t h = zero_held(&base);
  EXPECT_TRUE(nullcount_has(unhide(h)));
  alaska_hfree(unhide(h));
  EXPECT_EQ(g_released.load(), 1);
  EXPECT_EQ(g_on_set_at_release.load(), 0);
  EXPECT_FALSE(nullcount_has(unhide(h)));
  EXPECT_EQ(g_frees.load(), 0);
  detach(unhide(base), kP);
  release_pin(&h);
  EXPECT_EQ(g_frees.load(), 1);
}

// The program frees a handle that is still referenced: it is left to the GC, a
// cycle candidate with alaska's policy on, and freed once the reference goes.
__attribute__((noinline)) static uintptr_t counted_freed(volatile uintptr_t *base) {
  void *h = alaska_halloc(32);
  alaska_pin(h);
  alaska_inc_refcount(h);
  *base = hide(alaska_translate(h));
  alaska_hfree(h);
  return hide(h);
}
__attribute__((noinline)) static void drop(volatile uintptr_t *h) { alaska_dec_refcount(unhide(*h)); }

TEST_F(Release, ProgramFreeOfAReferencedHandleLeavesItToTheGC) {
  volatile uintptr_t base = 0;
  volatile uintptr_t h = counted_freed(&base);
  EXPECT_EQ(g_frees.load(), 0);
  EXPECT_EQ(mask(unhide(base)), kA);
  EXPECT_GT(alaska_cycle_candidate_count(), 0ul);
  release_pin(&h);
  reclaim();
  EXPECT_TRUE(kept(&h));
  drop(&h);
  reclaim();
  EXPECT_TRUE(freed(h));
  EXPECT_EQ(g_frees.load(), 1);
  EXPECT_EQ(g_last_how.load(), ALASKA_REL_IF_LAST | ALASKA_REL_BARRIER);
}

// A handle the program freed while a client held it, referenced again since:
// the client's last detach is refused, alaska's policy comes back, and the GC
// frees it once the reference goes.
__attribute__((noinline)) static uintptr_t held_freed(volatile uintptr_t *base) {
  void *h = alaska_halloc(32);
  alaska_pin(h);
  *base = hide(alaska_translate(h));
  attach(unhide(*base), kP);
  alaska_hfree(h);
  alaska_inc_refcount(h);
  return hide(h);
}

TEST_F(Release, ADetachOfAReferencedHandleIsRefused) {
  volatile uintptr_t base = 0;
  volatile uintptr_t h = held_freed(&base);
  EXPECT_EQ(mask(unhide(base)), kP);
  detach(unhide(base), kP);
  EXPECT_EQ(g_frees.load(), 0);
  EXPECT_EQ(mask(unhide(base)), kA);
  EXPECT_TRUE(kept(&h));
  release_pin(&h);
  drop(&h);
  reclaim();
  EXPECT_TRUE(freed(h));
  EXPECT_EQ(g_frees.load(), 1);
}

// a <-> b, unreferenced, both cycle candidates; pinned (bases out) till unpinned.
__attribute__((noinline)) static void dead_cycle(volatile uintptr_t c[2], volatile uintptr_t b[2]) {
  void *x = alaska_halloc(32), *y = alaska_halloc(32);
  alaska_pin(x);
  alaska_pin(y);
  ((void **)alaska_translate(x))[0] = y;
  alaska_inc_refcount(y);
  ((void **)alaska_translate(y))[0] = x;
  alaska_inc_refcount(x);
  alaska_inc_refcount(x);
  alaska_dec_refcount(x);
  alaska_inc_refcount(y);
  alaska_dec_refcount(y);
  b[0] = hide(alaska_translate(x));
  b[1] = hide(alaska_translate(y));
  c[0] = hide(x);
  c[1] = hide(y);
}

// The collector's members are released without dec-on-free, each once.
TEST_F(Release, CycleMembersAreReleasedOnceWithoutDecrements) {
  volatile uintptr_t c[2];
  volatile uintptr_t b[2];
  dead_cycle(c, b);
  release_pin(&c[0]);
  release_pin(&c[1]);
  collect();
  reclaim();
  EXPECT_TRUE(freed(c[0]));
  EXPECT_TRUE(freed(c[1]));
  EXPECT_EQ(g_frees.load(), 2);
  EXPECT_EQ(g_last_how.load(), ALASKA_REL_IF_LAST | ALASKA_REL_BARRIER | ALASKA_REL_NO_DEC);
}

// A member another policy holds is a root: the whole cycle is kept, and collected
// once the hold goes.
TEST_F(Release, ACycleMemberAnotherPolicyHoldsIsARoot) {
  volatile uintptr_t c[2];
  volatile uintptr_t b[2];
  dead_cycle(c, b);
  attach(unhide(b[1]), kP);
  release_pin(&c[0]);
  release_pin(&c[1]);
  collect();
  reclaim();
  EXPECT_TRUE(kept(&c[0]));
  EXPECT_TRUE(kept(&c[1]));
  EXPECT_EQ(g_frees.load(), 0);
  detach_h(&c[1], kP);
  collect();
  reclaim();
  EXPECT_TRUE(freed(c[0]));
  EXPECT_TRUE(freed(c[1]));
  EXPECT_EQ(g_frees.load(), 2);
}
#endif
