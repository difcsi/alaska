#include <gtest/gtest.h>
#include <alaska.h>
#include <pthread.h>
#include <signal.h>
#include <sched.h>
#include <unistd.h>
#include <errno.h>
#include <atomic>
#include <string>
#include <chrono>
#include <unwind.h>
#include <vector>
#include <dlfcn.h>
#include <execinfo.h>
#include <thread>
#include <sys/syscall.h>
#include <dirent.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <spawn.h>
#include <fcntl.h>
#include <string.h>
#include "libc_thread.hpp"
#include <alaska/core/Runtime.hpp>
#include <alaska/util/NoStop.hpp>

// The stop-the-world itself, as the refcount runtime's barriers drive it.

#if ALASKA_ENABLE_REFCOUNT

static void *exit_early(void *) {
  pthread_exit(nullptr);
  return nullptr;
}

// A thread that ends in pthread_exit never returns from its start function. It
// must still leave the barrier's registry, or every later barrier signals a dead
// thread and waits for it.
TEST(Barrier, AThreadThatCalledPthreadExitIsNotWaitedFor) {
  pthread_t t;
  ASSERT_EQ(pthread_create(&t, nullptr, exit_early, nullptr), 0);
  ASSERT_EQ(pthread_join(t, nullptr), 0);
  for (int i = 0; i < 1000; i++) alaska_hfree(alaska_halloc(32));
  testing::internal::CaptureStderr();
  alaska_refcount_reclaim();
  EXPECT_EQ(testing::internal::GetCapturedStderr(), "");  // the barrier ran
}

// A registered thread that never answers (here it blocks the barrier's signal)
// fails the barrier, with every lock released; nothing ran, and it says so,
// naming the thread once. As it blocks the signal, soon (at a second look 90 ms
// after the first), not after a second.
// Once the thread answers again, barriers work.
static bool soon(std::chrono::steady_clock::time_point t0) {
  return std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(500);
}

TEST(Barrier, AThreadThatNeverStopsFailsTheBarrierCleanly) {
  std::atomic<int> step{0};
  std::atomic<long> tid{0};
  // From before the thread exists: the periodic barrier may stop this thread before
  // it sees step 1, and fail on the new one meanwhile.
  testing::internal::CaptureStderr();
  std::thread t([&] {
    tid = syscall(SYS_gettid);
    pthread_setname_np(pthread_self(), "blocks-usr2");
    sigset_t usr2;
    sigemptyset(&usr2);
    sigaddset(&usr2, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &usr2, nullptr);
    step = 1;
    while (step != 2) sched_yield();
    pthread_sigmask(SIG_UNBLOCK, &usr2, nullptr);
    step = 3;
    while (step != 4) sched_yield();
  });
  while (step != 1) sched_yield();
  auto t0 = std::chrono::steady_clock::now();
  alaska_refcount_reclaim();
  EXPECT_TRUE(soon(t0));
  std::string err = testing::internal::GetCapturedStderr();
  EXPECT_NE(err.find("alaska_refcount_reclaim did nothing"), std::string::npos) << err;
  std::string named = "thread " + std::to_string(tid.load()) + " (blocks-usr2) did not stop";
  EXPECT_NE(err.find(named), std::string::npos) << err;
  testing::internal::CaptureStderr();
  alaska_refcount_reclaim();
  err = testing::internal::GetCapturedStderr();
  EXPECT_NE(err.find("alaska_refcount_reclaim did nothing"), std::string::npos) << err;
  EXPECT_EQ(err.find(named), std::string::npos) << err;  // said once
  step = 2;
  while (step != 3) sched_yield();
  testing::internal::CaptureStderr();
  alaska_refcount_reclaim();
  err = testing::internal::GetCapturedStderr();
  EXPECT_EQ(err.find("alaska_refcount_reclaim did nothing"), std::string::npos) << err;
  step = 4;
  t.join();
}

// The same for a thread libc's pthread_create made, which never registered with
// the barrier: it is stopped like any other, so one that blocks the signal fails
// the barrier at once, and the barrier thread backs off from it.
TEST(Barrier, AnUntrackedThreadThatNeverStopsFailsTheBarrierCleanly) {
  std::atomic<int> step{0};
  std::atomic<long> tid{0};
  // From before the thread exists: the periodic barrier may stop this thread before
  // it sees step 1, and fail on the new one meanwhile.
  testing::internal::CaptureStderr();
  LibcThread t([&] {
    tid = syscall(SYS_gettid);
    pthread_setname_np(pthread_self(), "blocks-usr2");
    sigset_t usr2;
    sigemptyset(&usr2);
    sigaddset(&usr2, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &usr2, nullptr);
    step = 1;
    while (step != 2) sched_yield();
    pthread_sigmask(SIG_UNBLOCK, &usr2, nullptr);
    step = 3;
    while (step != 4) sched_yield();
  });
  EXPECT_TRUE(t.ok());
  while (t.ok() && step != 1) sched_yield();
  auto t0 = std::chrono::steady_clock::now();
  alaska_refcount_reclaim();
  EXPECT_TRUE(soon(t0));
  std::string err = testing::internal::GetCapturedStderr();
  ASSERT_TRUE(t.ok());
  EXPECT_NE(err.find("alaska_refcount_reclaim did nothing"), std::string::npos) << err;
  std::string named = "thread " + std::to_string(tid.load()) + " (blocks-usr2) did not stop";
  EXPECT_NE(err.find(named), std::string::npos) << err;
  testing::internal::CaptureStderr();
  if (alaska_barrier_period_ms() != 0) {
    auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (alaska_barrier_period_ms() < 200 && std::chrono::steady_clock::now() < give_up)
      usleep(10 * 1000);
    EXPECT_GE(alaska_barrier_period_ms(), 200ul);
  }
  alaska_refcount_reclaim();
  err = testing::internal::GetCapturedStderr();
  EXPECT_NE(err.find("alaska_refcount_reclaim did nothing"), std::string::npos) << err;
  EXPECT_EQ(err.find(named), std::string::npos) << err;  // said once
  step = 2;
  while (step != 3) sched_yield();
  testing::internal::CaptureStderr();
  alaska_refcount_reclaim();
  err = testing::internal::GetCapturedStderr();
  EXPECT_EQ(err.find("alaska_refcount_reclaim did nothing"), std::string::npos) << err;
  step = 4;
  t.join();
}

// An untracked thread's stack that cannot all be read (here a page of its frame
// is made unreadable): the scan does not stop short silently; the GC and
// compaction do nothing, and say why. Then the thread runs a barrier itself, which
// cannot scan its own stack either: a second cause, said too.
TEST(Barrier, AnUntrackedStackThatCannotBeReadStopsTheGC) {
  static int runs = 0;
  if (runs++) {
    GTEST_SKIP() << "each cause is said once a process: the first run says it";
  }
  std::atomic<int> step{0};
  std::atomic<long> tid{0};
  testing::internal::CaptureStderr();
  LibcThread t([&] {
    tid = syscall(SYS_gettid);
    alignas(4096) volatile char frame[3 * 4096];
    frame[0] = 1;
    char *page = (char *)(((uintptr_t)frame + 4095) & ~(uintptr_t)4095);
    if (mprotect(page, 4096, PROT_NONE) != 0) step = -1;
    if (step == 0) step = 1;
    while (step == 1) sched_yield();
    alaska_refcount_reclaim();
    mprotect(page, 4096, PROT_READ | PROT_WRITE);
    step = 3;
  });
  ASSERT_TRUE(t.ok());
  while (step == 0) sched_yield();
  ASSERT_EQ(step.load(), 1);
  alaska_refcount_reclaim();
  step = 2;
  while (step != 3) sched_yield();
  t.join();
  std::string err = testing::internal::GetCapturedStderr();
  std::string named = "thread " + std::to_string(tid.load()) + " has no known stack top ";
  EXPECT_NE(err.find(named + "(part of its stack could not be read)"), std::string::npos) << err;
  EXPECT_NE(err.find(named + "(it never registered, and its stack cannot be read)"),
      std::string::npos)
      << err;
}

// A thread that blocks the barrier's signal for a moment (as posix_spawn does while
// its child execs) is waited for, not taken for one that never answers: the
// barrier runs once it unblocks. One of each kind of thread.
TEST(Barrier, AThreadThatBlocksTheSignalForAMomentIsWaitedFor) {
  std::atomic<int> ready{0};
  auto body = [&] {
    sigset_t usr2;
    sigemptyset(&usr2);
    sigaddset(&usr2, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &usr2, nullptr);
    ready++;
    usleep(20 * 1000);
    pthread_sigmask(SIG_UNBLOCK, &usr2, nullptr);
  };
  testing::internal::CaptureStderr();
  std::thread a(body);
  LibcThread b(body);
  EXPECT_TRUE(b.ok());
  while (ready != (b.ok() ? 2 : 1)) sched_yield();
  alaska_refcount_reclaim();
  a.join();
  b.join();
  std::string err = testing::internal::GetCapturedStderr();
  EXPECT_EQ(err.find("did nothing"), std::string::npos) << err;
  EXPECT_EQ(err.find("did not stop"), std::string::npos) << err;
}

// Under a /proc of another pid namespace (unshare -p without a /proc of its own),
// /proc/self/task lists tids that tgkill does not know. The barrier must not take
// them for threads that keep leaving (it went on listing them for ever, holding
// its locks): the GC and compaction do nothing, and it says why. The test runs
// itself in such a namespace, with ALASKA_TEST_PIDNS_CHILD set.
TEST(Barrier, AProcOfAnotherPidNamespaceStopsTheGC) {
  if (getenv("ALASKA_TEST_PIDNS_CHILD")) {
    for (int i = 0; i < 3; i++) alaska_refcount_reclaim();
    fprintf(stderr, "child done\n");
    return;
  }
  if (system("unshare -Urpf true >/dev/null 2>&1") != 0) {
    GTEST_SKIP() << "no unprivileged pid namespaces here";
  }
  char self[4096];
  ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
  ASSERT_GT(n, 0);
  self[n] = '\0';
  std::string cmd = std::string("ALASKA_TEST_PIDNS_CHILD=1 timeout -s KILL 60 unshare -Urpf '") + self +
                    "' --gtest_filter=Barrier.AProcOfAnotherPidNamespaceStopsTheGC 2>&1";
  FILE *p = popen(cmd.c_str(), "r");
  ASSERT_NE(p, nullptr);
  std::string out;
  char buf[512];
  while (fgets(buf, sizeof(buf), p)) out += buf;
  EXPECT_EQ(pclose(p), 0) << out;
  EXPECT_NE(out.find("child done"), std::string::npos) << out;
  EXPECT_NE(out.find("another pid namespace"), std::string::npos) << out;
}

// Untracked threads that a barrier saw come and go, by returning or by
// pthread_exit: each is forgotten once gone, its slot taken by the next, and the
// barriers after it run. (Without the registry it fails for want of the symbol.)
TEST(Barrier, UntrackedThreadsThatExitAreForgotten) {
  ASSERT_NE(&alaska::barrier::untracked_slots, nullptr) << "no registry of untracked threads";
  testing::internal::CaptureStderr();
  size_t before = alaska::barrier::untracked_slots();
  for (int round = 0; round < 1000; round++) {
    std::atomic<int> step{0};
    LibcThread t([&, round] {
      step = 1;
      while (step != 2) sched_yield();
      if (round % 2) pthread_exit(nullptr);
    });
    ASSERT_TRUE(t.ok());
    while (step != 1) sched_yield();
    alaska_refcount_reclaim();  // it takes part
    step = 2;
    t.join();
  }
  alaska_refcount_reclaim();
  std::string err = testing::internal::GetCapturedStderr();
  EXPECT_EQ(err.find("did nothing"), std::string::npos) << err;
  EXPECT_EQ(err.find("did not stop"), std::string::npos) << err;
  EXPECT_LE(alaska::barrier::untracked_slots(), before + 4);
}

// The barrier thread runs no program code: a program's signal handler never runs
// on it. It takes the barrier's signal, and none a program sends.
TEST(Barrier, TheBarrierThreadTakesNoProgramSignal) {
  bool found = false;
  DIR *d = opendir("/proc/self/task");
  ASSERT_NE(d, nullptr);
  while (struct dirent *e = readdir(d)) {
    if (e->d_name[0] == '.') continue;
    std::string task = std::string("/proc/self/task/") + e->d_name;
    char comm[32] = {0};
    FILE *f = fopen((task + "/comm").c_str(), "r");
    if (f == nullptr) continue;
    bool named = fgets(comm, sizeof(comm), f) && std::string(comm) == "alaska-barrier\n";
    fclose(f);
    if (!named) continue;
    found = true;
    auto sigblk = [&] {
      unsigned long long blocked = ~0ull;
      char line[256];
      FILE *st = fopen((task + "/status").c_str(), "r");
      if (st == nullptr) return blocked;
      while (fgets(line, sizeof(line), st))
        if (sscanf(line, "SigBlk: %llx", &blocked) == 1) break;
      fclose(st);
      return blocked;
    };
    auto bit = [](int sig) { return 1ull << (sig - 1); };
    // SIGUSR2 reads blocked while the thread has not started yet (glibc starts a
    // thread with every signal blocked) and while it is in the barrier's handler:
    // read again until it is not, for up to 5 s.
    auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    unsigned long long blocked = sigblk();
    while ((blocked & bit(SIGUSR2)) && std::chrono::steady_clock::now() < give_up) {
      usleep(1000);
      blocked = sigblk();
    }
    for (int sig : {SIGUSR1, SIGINT, SIGTERM, SIGALRM, SIGCHLD, SIGPIPE})
      EXPECT_NE(blocked & bit(sig), 0ull) << sig;
    EXPECT_EQ(blocked & bit(SIGUSR2), 0ull);
  }
  closedir(d);
  EXPECT_TRUE(found);
}

// The barrier signals every thread: a blocking call is restarted, not failed.
TEST(Barrier, ABlockingReadSurvivesTheBarrier) {
  int fds[2];
  ASSERT_EQ(pipe(fds), 0);
  std::atomic<long> got{-2};
  std::atomic<int> err{0};
  std::thread t([&] {
    char c;
    long n = read(fds[0], &c, 1);
    err = n < 0 ? errno : 0;
    got = n;
  });
  for (int i = 0; i < 5; i++) alaska_refcount_reclaim();  // each signals the reader
  ASSERT_EQ(write(fds[1], "x", 1), 1);
  t.join();
  EXPECT_EQ(got.load(), 1) << "errno " << err.load();
  close(fds[0]);
  close(fds[1]);
}

// Threads that load and unload libraries, walk their stacks and unwind -- all of
// which take the dynamic loader's lock -- while they allocate and the barrier
// stops them wherever they are. Nothing in a barrier may need that lock (main-rc
// hung in libunwind there). ALASKA_STRESS_SECONDS sets the length (default 2).
TEST(Barrier, LoaderLockUsersDoNotHangIt) {
  const char *env = getenv("ALASKA_STRESS_SECONDS");
  double seconds = env ? atof(env) : 2.0;
  auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
  static const char *libs[] = {"libz.so.1", "libbz2.so.1", "libexpat.so.1", "libffi.so.8"};
  std::atomic<bool> stop{false};
  std::atomic<long> ops{0};
  testing::internal::CaptureStderr();
  std::vector<std::thread> ts;
  for (int id = 0; id < 8; id++) {
    ts.emplace_back([&, id] {
      unsigned seed = 7 + id;
      while (!stop.load(std::memory_order_relaxed)) {
        seed = seed * 1103515245 + 12345;
        switch ((seed >> 16) % 4) {
          case 0: {
            void *lib = dlopen(libs[(seed >> 8) % 4], RTLD_NOW | RTLD_LOCAL);
            if (lib) {
              dlsym(lib, "nonexistent_symbol");
              dlclose(lib);
            }
            break;
          }
          case 1: {
            void *frames[64];
            backtrace(frames, 64);
            break;
          }
          case 2: {
            // What a C++ throw's search phase does (the tests build without
            // exceptions): walk the frames through the unwinder's FDE lookup.
            int frames = 0;
            _Unwind_Backtrace([](struct _Unwind_Context *, void *n) {
              ++*(int *)n;
              return _URC_NO_REASON;
            }, &frames);
            break;
          }
          default: {
            void *h[16];
            for (auto &x : h) {
              x = alaska_halloc(32);
              alaska_inc_refcount(x);
            }
            for (auto &x : h) {
              alaska_dec_refcount(x);
              alaska_hfree(x);
            }
          }
        }
        ops++;
      }
    });
  }
  long barriers = 0;
  while (std::chrono::steady_clock::now() < end) {
    alaska_refcount_reclaim();
    barriers++;
  }
  stop = true;
  for (auto &t : ts) t.join();
  std::string err = testing::internal::GetCapturedStderr();
  EXPECT_EQ(err.find("did nothing"), std::string::npos) << err;
  // The periodic barrier thread's failures too: they name the thread that did not stop.
  EXPECT_EQ(err.find("did not stop for a barrier"), std::string::npos) << err;
  EXPECT_GT(barriers, 10);
  fprintf(stderr, "%ld barriers, %ld operations\n", barriers, ops.load());
}

#endif

// Code in the stop-the-world takes the huge allocator's lock (here a lookup of a
// raw object by address, as liballocs makes). Threads that take it all the time
// are never stopped holding it: every barrier completes. They look up an address
// no raw object holds, among many mappings, so that each lookup walks them all
// holding the lock and a barrier signal lands in there often. A hang fails the
// test: an alarm ends the process (every thread is stopped then).
static void *g_raw_probe;
static void probe_raw(void *) { (void)alaska_object_base(g_raw_probe); }
static void hung(int) {
  static const char msg[] = "a barrier hung: a thread was stopped holding the huge allocator's lock\n";
  (void)!write(STDERR_FILENO, msg, sizeof(msg) - 1);
  _exit(1);
}

TEST(Barrier, NoThreadIsStoppedHoldingTheHugeAllocatorsLock) {
  constexpr int kMaps = 2000;  // each a mapping of its own, found by a walk under the lock
  std::vector<void *> maps(kMaps);
  for (auto &m : maps) m = alaska_halloc(512 * 1024);
  g_raw_probe = maps[kMaps / 2];
  std::atomic<bool> stop{false};
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; t++)
    threads.emplace_back([&] {
      int nowhere;
      while (!stop) (void)alaska_object_base(&nowhere);
    });
  struct sigaction sa = {}, old;
  sa.sa_handler = hung;
  sigaction(SIGALRM, &sa, &old);
  alarm(30);
  struct alaska_barrier_config cfg = {probe_raw, nullptr};
  auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  int ran = 0;
  while (std::chrono::steady_clock::now() < end) {
    if (alaska_ctl(ALASKA_CTL_RUN_BARRIER, (uint64_t)&cfg) == ALASKA_SUCCESS) ran++;
    usleep(1000);
  }
  alarm(0);
  sigaction(SIGALRM, &old, nullptr);
  stop = true;
  for (auto &t : threads) t.join();
  EXPECT_GT(ran, 0);
  for (auto *m : maps) alaska_hfree(m);
}

// While a thread does not stop, every barrier fails and parks the others for up
// to a second: the barrier thread waits longer and longer between tries, and
// back to 50 ms once the thread answers. A failure prints nothing on stdout.
static unsigned long wait_for_period(bool (*ok)(unsigned long), int seconds) {
  auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
  unsigned long p = alaska_barrier_period_ms();
  while (!ok(p) && std::chrono::steady_clock::now() < give_up) {
    usleep(10 * 1000);
    p = alaska_barrier_period_ms();
  }
  return p;
}

TEST(Barrier, TheBarrierThreadBacksOffWhileAThreadDoesNotStop) {
  if (alaska_barrier_period_ms() == 0) GTEST_SKIP() << "no barrier thread";
  ASSERT_EQ(wait_for_period([](unsigned long p) { return p == 50; }, 10), 50ul);
  std::atomic<int> step{0};
  std::thread t([&] {
    sigset_t usr2;
    sigemptyset(&usr2);
    sigaddset(&usr2, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &usr2, nullptr);
    step = 1;
    while (step != 2) sched_yield();
    pthread_sigmask(SIG_UNBLOCK, &usr2, nullptr);
    step = 3;
    while (step != 4) sched_yield();
  });
  while (step != 1) sched_yield();
  testing::internal::CaptureStderr();
  testing::internal::CaptureStdout();
  // Two failed barriers: 100 ms, then 200 ms.
  EXPECT_GE(wait_for_period([](unsigned long p) { return p >= 200; }, 10), 200ul);
  step = 2;
  while (step != 3) sched_yield();
  EXPECT_EQ(wait_for_period([](unsigned long p) { return p == 50; }, 10), 50ul);
  std::string out = testing::internal::GetCapturedStdout();
  testing::internal::GetCapturedStderr();
  EXPECT_EQ(out.find("Barrier failed"), std::string::npos) << out;
  step = 4;
  t.join();
}

#if ALASKA_ENABLE_DEFER_RC
// The increments logged since the last barrier are applied at exit, in one more
// barrier. If a thread does not stop, that barrier fails, and exit says so, once.
// The exit is a child's: this test runs itself with ALASKA_TEST_EXIT_CHILD set.
TEST(Barrier, ExitSaysSoWhenItsLastDrainIsDeclined) {
  if (getenv("ALASKA_TEST_EXIT_CHILD")) {
    std::thread([] {
      sigset_t usr2;
      sigemptyset(&usr2);
      sigaddset(&usr2, SIGUSR2);
      pthread_sigmask(SIG_BLOCK, &usr2, nullptr);
      while (true) pause();
    }).detach();
    usleep(10 * 1000);
    exit(0);
  }
  char self[4096];
  ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
  ASSERT_GT(n, 0);
  self[n] = '\0';
  std::string cmd = std::string("ALASKA_TEST_EXIT_CHILD=1 '") + self +
                    "' --gtest_filter=Barrier.ExitSaysSoWhenItsLastDrainIsDeclined 2>&1";
  FILE *p = popen(cmd.c_str(), "r");
  ASSERT_NE(p, nullptr);
  std::string out;
  char buf[512];
  while (fgets(buf, sizeof(buf), p)) out += buf;
  EXPECT_EQ(pclose(p), 0) << out;
  const std::string said = "were not applied at exit";
  size_t at = out.find(said);
  EXPECT_NE(at, std::string::npos) << out;
  if (at != std::string::npos) { EXPECT_EQ(out.find(said, at + 1), std::string::npos) << out; }
}
#endif

// liballocs asks whether the calling thread is the one that has stopped the world.
// Nonzero only on it, from before the stop until after the release.
static bool in_barrier_here(int *seen) {
  auto &rt = alaska::Runtime::get();
  alaska_hfree(alaska_halloc(32));  // makes this thread's cache before with_barrier needs its locks
  return rt.with_barrier([&]() { *seen = alaska_world_stopped_by_me(); });
}

TEST(Barrier, NoThreadHasStoppedTheWorldOutsideABarrier) {
  EXPECT_EQ(alaska_world_stopped_by_me(), 0);
  int other = -1;
  std::thread t([&] { other = alaska_world_stopped_by_me(); });
  t.join();
  EXPECT_EQ(other, 0);
}

#if ALASKA_ENABLE_REFCOUNT
TEST(Barrier, TheThreadThatStopsTheWorldSaysSoOnlyWhileItIsStopped) {
  int seen = 0;
  ASSERT_TRUE(in_barrier_here(&seen));
  EXPECT_NE(seen, 0);
  EXPECT_EQ(alaska_world_stopped_by_me(), 0);
}

TEST(Barrier, OnlyTheStoppingThreadSaysTheWorldIsStopped) {
  std::atomic<int> step{0};
  std::atomic<int> before{-1}, after{-1};
  std::thread t([&] {
    before = alaska_world_stopped_by_me();
    step = 1;
    while (step != 2) sched_yield();
    after = alaska_world_stopped_by_me();
  });
  while (step != 1) sched_yield();
  int seen = 0;
  ASSERT_TRUE(in_barrier_here(&seen));
  step = 2;
  t.join();
  EXPECT_NE(seen, 0);
  EXPECT_EQ(before.load(), 0);
  EXPECT_EQ(after.load(), 0);  // stopped meanwhile or not, never the stopper
}

// A barrier that fails (a thread blocks the signal) leaves nothing set.
TEST(Barrier, AFailedBarrierDoesNotLeaveTheThreadSayingTheWorldIsStopped) {
  std::atomic<int> step{0};
  testing::internal::CaptureStderr();
  std::thread t([&] {
    sigset_t usr2;
    sigemptyset(&usr2);
    sigaddset(&usr2, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &usr2, nullptr);
    step = 1;
    while (step != 2) sched_yield();
    pthread_sigmask(SIG_UNBLOCK, &usr2, nullptr);
  });
  while (step != 1) sched_yield();
  int seen = 0;
  EXPECT_FALSE(in_barrier_here(&seen));
  EXPECT_EQ(seen, 0);  // the callback did not run
  EXPECT_EQ(alaska_world_stopped_by_me(), 0);
  step = 2;
  t.join();
  testing::internal::GetCapturedStderr();
}

// This test binary again, running test `name` alone with `mode` in
// ALASKA_TEST_CHILD (and `more_env`, if given), its output dropped. Waits at most
// `wait_ms` for it to end, sending `sig` (if not 0) after `sig_after_ms`; then
// kills it. Its wait status, or -1 if it had to be killed.
static int run_child(const char *name, const char *mode, int wait_ms, int sig = 0,
                     int sig_after_ms = 0, const char *more_env = nullptr) {
  char self[4096];
  ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
  if (n <= 0) return -2;
  self[n] = '\0';
  std::string filter = std::string("--gtest_filter=") + name;
  std::string env = std::string("ALASKA_TEST_CHILD=") + mode;
  std::vector<char *> envp;
  extern char **environ;
  for (char **e = environ; *e; e++) envp.push_back(*e);
  envp.push_back((char *)env.c_str());
  if (more_env) envp.push_back((char *)more_env);
  envp.push_back(nullptr);
  // pthread_exit unwinds main's stack, which gtest would catch as an exception.
  char nocatch[] = "--gtest_catch_exceptions=0";
  char *argv[] = {self, (char *)filter.c_str(), nocatch, nullptr};
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
  posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
  pid_t pid;
  int rc = posix_spawn(&pid, self, &fa, nullptr, argv, envp.data());
  posix_spawn_file_actions_destroy(&fa);
  if (rc != 0) return -2;
  int status = 0;
  for (int ms = 0; ms < wait_ms; ms += 10) {
    if (sig && ms == sig_after_ms) kill(pid, sig);
    if (waitpid(pid, &status, WNOHANG) == pid) return status;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  kill(pid, SIGKILL);
  waitpid(pid, &status, 0);
  return -1;
}

static void *short_worker(void *) {
  usleep(50 * 1000);
  return nullptr;
}
static void *endless_worker(void *) {
  while (true) pause();
  return nullptr;
}

// main calls pthread_exit and its workers end: the process ends as glibc ends
// it when its last thread exits, exit(0), though the barrier thread lives on.
TEST(Barrier, AProcessWhoseMainCalledPthreadExitEndsWithItsLastWorker) {
  const char *mode = getenv("ALASKA_TEST_CHILD");
  if (mode && strcmp(mode, "main-exit") == 0) {
    pthread_t t;
    pthread_create(&t, nullptr, short_worker, nullptr);
    pthread_exit(nullptr);
  }
  int status = run_child("Barrier.AProcessWhoseMainCalledPthreadExitEndsWithItsLastWorker",
                         "main-exit", 10000);
  ASSERT_NE(status, -1) << "still running after 10 s";
  ASSERT_TRUE(WIFEXITED(status)) << status;
  EXPECT_EQ(WEXITSTATUS(status), 0);
}

// main calls pthread_exit while a worker runs on: SIGTERM still ends the process.
TEST(Barrier, SigtermEndsAProcessWhoseMainCalledPthreadExit) {
  const char *mode = getenv("ALASKA_TEST_CHILD");
  if (mode && strcmp(mode, "main-exit-term") == 0) {
    pthread_t t;
    pthread_create(&t, nullptr, endless_worker, nullptr);
    pthread_exit(nullptr);
  }
  int status = run_child("Barrier.SigtermEndsAProcessWhoseMainCalledPthreadExit", "main-exit-term",
                         5000, SIGTERM, 500);
  ASSERT_NE(status, -1) << "SIGTERM did not end it";
  ASSERT_TRUE(WIFSIGNALED(status)) << status;
  EXPECT_EQ(WTERMSIG(status), SIGTERM);
}

// fork() from a process whose threads allocate, free and stop for barriers all the
// while: each child, whose only thread is the one that forked, allocates, frees and
// runs a barrier at once (no thread of the parent's to wait for, no lock one of
// them held), has a barrier thread of its own, and exits; nothing is said.
static int fork_child_work(void) {
  for (int i = 0; i < 1000; i++) alaska_hfree(alaska_halloc(16 + i % 64));
  auto t0 = std::chrono::steady_clock::now();
  alaska_refcount_reclaim();
  if (std::chrono::steady_clock::now() - t0 > std::chrono::milliseconds(500)) return 2;
  if (alaska_barrier_period_ms() == 0) return 3;
  DIR *d = opendir("/proc/self/task");  // this thread and a barrier thread
  int tasks = 0;
  if (d) {
    while (struct dirent *e = readdir(d))
      if (e->d_name[0] != '.') tasks++;
    closedir(d);
  }
  return tasks == 2 ? 0 : 4;
}

TEST(Barrier, AForkedChildHasNoneOfItsParentsThreadsOrLocks) {
  std::atomic<bool> stop{false};
  std::vector<std::thread> workers;
  for (int w = 0; w < 4; w++)
    workers.emplace_back([&] {
      std::vector<void *> keep;
      while (!stop) {
        for (int i = 0; i < 64; i++) keep.push_back(alaska_halloc(16 + i));
        for (void *h : keep) alaska_hfree(h);
        keep.clear();
      }
    });
  std::atomic<bool> stop_barriers{false};
  std::thread barriers([&] {
    while (!stop_barriers) alaska_refcount_reclaim();
  });
  int bad = 0;
  std::string said;
  for (int f = 0; f < 50 && bad == 0; f++) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    pid_t pid = fork();
    if (pid == 0) {
      dup2(fds[1], 2);
      close(fds[0]);
      _exit(fork_child_work());
    }
    close(fds[1]);
    int status = 0;
    bool done = false;
    for (int ms = 0; ms < 5000 && !done; ms += 5) {
      done = waitpid(pid, &status, WNOHANG) == pid;
      if (!done) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (!done) {
      kill(pid, SIGKILL);
      waitpid(pid, &status, 0);
      bad = 1;
      said = "fork " + std::to_string(f) + ": the child hung";
    } else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
      bad = 1;
      said = "fork " + std::to_string(f) + ": the child ended with status " + std::to_string(status);
    }
    char buf[512];
    ssize_t n;
    while ((n = read(fds[0], buf, sizeof buf)) > 0) said.append(buf, (size_t)n);
    close(fds[0]);
    if (said.size()) bad = 1;
  }
  stop = true;
  stop_barriers = true;
  for (auto &t : workers) t.join();
  barriers.join();
  EXPECT_EQ(bad, 0) << said;
}

// A barrier's signal that finds a thread in a no-stop region is owed: the thread
// stops as its outermost region ends, at once, not at the next signal. Children
// without the barrier thread, so that only the test's barriers run; the exit
// status says which check failed.
static std::atomic<int> g_barriers_run;
static void count_barrier(void *) { g_barriers_run++; }

static int owed_nested_child(void) {
  std::atomic<int> step{0};
  int code = 0;
  std::thread t([&] {
    {
      alaska::NoStopRegion outer;
      {
        alaska::NoStopRegion inner;
        step = 1;
        while (alaska::no_stop_owed == 0) {
        }
      }
      usleep(20 * 1000);
      if (g_barriers_run != 0 || alaska::no_stop_owed == 0) code = 1;  // the inner end stopped it
    }
    if (g_barriers_run != 1) code = 2;  // the outer end did not stop it
  });
  while (step != 1) sched_yield();
  struct alaska_barrier_config cfg = {count_barrier, nullptr};
  int rc = alaska_ctl(ALASKA_CTL_RUN_BARRIER, (uint64_t)&cfg);
  t.join();
  if (rc != ALASKA_SUCCESS) return 3;
  return code;
}

TEST(Barrier, AThreadInNestedNoStopRegionsStopsAsTheOutermostEnds) {
  const char *mode = getenv("ALASKA_TEST_CHILD");
  if (mode && strcmp(mode, "owed-nested") == 0) _exit(owed_nested_child());
  int status = run_child("Barrier.AThreadInNestedNoStopRegionsStopsAsTheOutermostEnds",
                         "owed-nested", 10000, 0, 0, "ALASKA_NO_BARRIER_THREAD=1");
  ASSERT_NE(status, -1) << "still running after 10 s";
  ASSERT_TRUE(WIFEXITED(status)) << status;
  EXPECT_EQ(WEXITSTATUS(status), 0);
}

// The barrier gives up on a thread that stays in its region (a second): the stop
// owed to it costs nothing as the region ends. The thread goes on, and the next
// barrier completes.
static int owed_closed_child(void) {
  std::atomic<int> step{0};
  int code = 0;
  std::thread t([&] {
    {
      alaska::NoStopRegion ns;
      step = 1;
      while (alaska::no_stop_owed == 0) {
      }
      while (step != 2) sched_yield();
    }
    if (alaska::no_stop_owed != 0) code = 1;
    if (g_barriers_run != 0) code = 2;
    step = 3;
  });
  while (step != 1) sched_yield();
  struct alaska_barrier_config cfg = {count_barrier, nullptr};
  if (alaska_ctl(ALASKA_CTL_RUN_BARRIER, (uint64_t)&cfg) == ALASKA_SUCCESS) code = 4;
  step = 2;
  auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (step != 3 && std::chrono::steady_clock::now() < give_up) sched_yield();
  if (step != 3) _exit(5);  // parked
  t.join();
  if (alaska_ctl(ALASKA_CTL_RUN_BARRIER, (uint64_t)&cfg) != ALASKA_SUCCESS || g_barriers_run != 1)
    return 6;
  return code;
}

TEST(Barrier, AStopOwedToAClosedBarrierStopsNothing) {
  const char *mode = getenv("ALASKA_TEST_CHILD");
  if (mode && strcmp(mode, "owed-closed") == 0) _exit(owed_closed_child());
  int status = run_child("Barrier.AStopOwedToAClosedBarrierStopsNothing", "owed-closed", 10000, 0,
                         0, "ALASKA_NO_BARRIER_THREAD=1");
  ASSERT_NE(status, -1) << "still running after 10 s";
  ASSERT_TRUE(WIFEXITED(status)) << status;
  EXPECT_EQ(WEXITSTATUS(status), 0);
}
#endif
