// Regression test: the stackscan reclaim with liballocs' free hook present but hfree
// not interposed -- what liballocs built without lifetime policies (its default)
// exports. The reclaim used to call the public hfree from inside the barrier, which
// takes the barrier thread's own thread-cache lock, already held: the barrier hung and
// every thread with it. Defines the hook, leaves zero-refcount garbage, and checks the
// reclaim frees it and the program keeps running. Exits non-zero (SIGALRM) on a hang.

#include <alaska.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#if !ALASKA_ENABLE_CYCLE_COLLECTION

int main(void) {
  printf("[refcount_reclaim_notify] ALASKA_ENABLE_CYCLE_COLLECTION is off; skipping.\n");
  return 0;
}

#else

#define N 1000

static volatile unsigned long notified;

// liballocs' hook for a freed Alaska object (src/allocators/alaska.c).
void __liballocs_notify_alaska_free(void *base) {
  (void)base;
  notified++;
}

// Drive each handle's count to 0 in this frame only, so no live stack slot holds it.
__attribute__((noinline)) static void make_garbage(void) {
  for (int i = 0; i < N; i++) {
    void *h = halloc(64);
    alaska_inc_refcount(h);
    alaska_dec_refcount(h);
  }
}

__attribute__((noinline)) static void scrub_stack(void) {
  volatile uintptr_t buf[4096];
  for (int i = 0; i < 4096; i++) buf[i] = (uintptr_t)i;
}

int main(void) {
  alarm(30);  // a hung barrier hangs this thread too: let SIGALRM fail the test
  make_garbage();
  scrub_stack();

  for (int i = 0; i < 500 && notified < N / 2; i++) usleep(20 * 1000);
  if (notified < N / 2) {
    fprintf(stderr, "[refcount_reclaim_notify] FAIL: only %lu of %d garbage handles reclaimed.\n",
        notified, N);
    return 1;
  }

  // Take this thread's thread-cache lock: blocks forever if a barrier never released it.
  usleep(200 * 1000);
  hfree(halloc(64));

  printf("[refcount_reclaim_notify] PASS: %lu garbage handles reclaimed with the free hook present.\n",
      notified);
  return 0;
}

#endif
