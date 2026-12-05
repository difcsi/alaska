// A thread that ends in pthread_exit must leave the runtime's thread registry.
// If it stays, every later barrier signals a thread that no longer exists, gives
// up after its retries and skips its work, so nothing is ever reclaimed again.
// Here a worker ends in pthread_exit, then (as in refcount_collect.c) we drop
// references to handles and wait for the background collector to reclaim them.
#include <alaska.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#if !ALASKA_ENABLE_REFCOUNT
int main(void) {
  printf("[refcount_thread_exit] ALASKA_ENABLE_REFCOUNT is off; skipping.\n");
  return 0;
}
#else

#define NUM_HANDLES 512
#define DEADLINE_MS 5000

static void *worker(void *arg) {
  free(malloc(64));
  pthread_exit(NULL);
}

__attribute__((noinline)) static void create_unreferenced_handles(void) {
  for (int i = 0; i < NUM_HANDLES; i++) {
    void *obj = halloc(64);
    if (obj == NULL) exit(1);
    alaska_inc_refcount(obj);
    alaska_dec_refcount(obj);
  }
}

__attribute__((noinline)) static void scrub_stack(void) {
  volatile uintptr_t buf[1024];
  for (int i = 0; i < 1024; i++) buf[i] = (uintptr_t)i;
}

static unsigned long now_ms(void) { return alaska_timestamp() / 1000000UL; }

int main(void) {
  pthread_t t;
  if (pthread_create(&t, NULL, worker, NULL) != 0) return 1;
  pthread_join(t, NULL);

  int baseline = alaska_nullcount_map_size();
  create_unreferenced_handles();
  scrub_stack();
  if (alaska_nullcount_map_size() < baseline + NUM_HANDLES / 2) {
    fprintf(stderr, "[refcount_thread_exit] FAIL: references were not dropped as expected\n");
    return 1;
  }

  unsigned long start = now_ms();
  int size;
  while ((size = alaska_nullcount_map_size()) > baseline && now_ms() - start < DEADLINE_MS)
    usleep(20 * 1000);
  if (size > baseline) {
    fprintf(stderr,
        "[refcount_thread_exit] FAIL: %d handle(s) uncollected after %lums with a "
        "pthread_exit'ed thread\n", size - baseline, now_ms() - start);
    return 1;
  }
  printf("[refcount_thread_exit] PASS: handles reclaimed within %lums after a pthread_exit\n",
      now_ms() - start);
  return 0;
}

#endif  // ALASKA_ENABLE_REFCOUNT
