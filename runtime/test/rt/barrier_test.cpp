#include <gtest/gtest.h>
#include <alaska.h>
#include <pthread.h>
#include <signal.h>
#include <sched.h>
#include <unistd.h>
#include <atomic>
#include <string>
#include <thread>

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
// fails the barrier after a second, with every lock released; nothing ran, and it
// says so. Once the thread answers again, barriers work.
TEST(Barrier, AThreadThatNeverStopsFailsTheBarrierCleanly) {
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
  alaska_refcount_reclaim();
  std::string err = testing::internal::GetCapturedStderr();
  EXPECT_NE(err.find("alaska_refcount_reclaim did nothing"), std::string::npos) << err;
  step = 2;
  while (step != 3) sched_yield();
  testing::internal::CaptureStderr();
  alaska_refcount_reclaim();
  err = testing::internal::GetCapturedStderr();
  EXPECT_EQ(err.find("alaska_refcount_reclaim did nothing"), std::string::npos) << err;
  step = 4;
  t.join();
}

#endif
