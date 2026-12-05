#include <gtest/gtest.h>
#include <alaska.h>
#include <pthread.h>
#include <string>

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

#endif
