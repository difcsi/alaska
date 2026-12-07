// Integration test: multithreaded reference-count reclamation.
//
// This is the concurrent counterpart of refcount_collect.c. Several mutator
// threads each create handles, give each a reference and immediately drop it, so
// every handle reaches refcount 0 and enters the runtime's nullcount map. We then
// prove the background barrier thread reclaims all of that garbage automatically
// -- WHILE every producer thread is still alive and parked.
//
// Why keep the workers alive: Anchorage reclaims with a stop-the-world barrier
// (runtime/rt/init.cpp + runtime/rt/refcount.cpp:reclaim_dead_handles). The
// barrier signals (SIGUSR2) every registered thread and waits for all of them to
// rendezvous; each thread conservatively marks its own stack + registers present
// before parking. If the collector could not stop a thread that is blocked in a
// syscall (here, parked in pthread_barrier_wait's futex), the world-stop would
// hang and nothing would be reclaimed. So holding N producer threads at a barrier
// across the collection is exactly what exercises *multithreaded* collection: the
// reclaim has to coordinate main + all workers, not just one thread.
//
// As in refcount_collect.c we drive refcounts through the public refcount API
// (the same functions the compiler's store barriers call) so the test
// deterministically targets the runtime's reclamation path, and each thread
// scrubs its own stack after producing so the conservative present-scan does not
// pin a stale handle word and leave a residual.
//
// Each thread keeps one reference to every handle it made until main has counted
// them: a counted handle cannot be reclaimed, so the count is exact, whenever the
// periodic barrier runs. Only then do the threads drop the references. The
// handles are kept complemented, so no scan takes them for roots.

#include <alaska.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#if !ALASKA_ENABLE_CYCLE_COLLECTION

// As refcount_collect.c: reclamation needs the GC.
int main(void) {
  printf("[refcount_collect_mt] ALASKA_ENABLE_CYCLE_COLLECTION is off; skipping.\n");
  return 0;
}

#else

#include <pthread.h>

#define NUM_THREADS 8
#define HANDLES_PER_THREAD 256
#define TOTAL_HANDLES (NUM_THREADS * HANDLES_PER_THREAD)
#define OBJ_SIZE 64

// More threads to rendezvous per barrier (250ms min interval) than the
// single-thread test, so allow a roomier budget. One or two barriers suffice.
#define DEADLINE_MS 10000
#define POLL_MS 20

// main + every worker meet here once all handles are made and referenced, once
// main has counted them, once the references are dropped, and once main has
// finished verifying reclamation. Between the last two rendezvous the workers are
// blocked on a barrier (a futex), i.e. alive but off-CPU, forcing the collector
// to stop them via signal to complete its world-stop.
static pthread_barrier_t produced;
static pthread_barrier_t counted;
static pthread_barrier_t dropped;
static pthread_barrier_t verified;

// Every handle, complemented: a global the present scan reads, so never as itself.
static uintptr_t hidden[NUM_THREADS][HANDLES_PER_THREAD];

// Allocate HANDLES_PER_THREAD handles and take one reference to each (refcount
// 1: not collectable), in a noinline frame that returns nothing: the handle
// values live only here, so after it returns they are on no live stack slot or
// callee-saved register.
__attribute__((noinline)) static void produce(int t) {
  for (int i = 0; i < HANDLES_PER_THREAD; i++) {
    void *obj = alaska_halloc(OBJ_SIZE);
    if (obj == NULL) {
      fprintf(stderr, "[refcount_collect_mt] halloc failed\n");
      exit(1);
    }
    alaska_inc_refcount(obj);
    hidden[t][i] = ~(uintptr_t)obj;
  }
}

// Drop each reference (refcount 0: the handle enters the nullcount map as
// collectable garbage).
__attribute__((noinline)) static void drop(int t) {
  for (int i = 0; i < HANDLES_PER_THREAD; i++) alaska_dec_refcount((void *)~hidden[t][i]);
}

// Overwrite this thread's stack region used by produce_garbage with non-handle
// words, so the conservative present-scan cannot mistake a leftover handle copy
// for a live root and pin it (see refcount_collect.c for the full rationale).
__attribute__((noinline)) static void scrub_stack(void) {
  volatile uintptr_t buf[1024];
  for (int i = 0; i < 1024; i++) buf[i] = (uintptr_t)i;
}

static void *worker(void *arg) {
  int t = (int)(intptr_t)arg;
  produce(t);
  // Apply this thread's deferred increments (the -defer preset), as counting the
  // set does, so main reads whole counts. Then scrub.
  (void)alaska_nullcount_map_size();
  scrub_stack();
  pthread_barrier_wait(&produced);
  pthread_barrier_wait(&counted);
  drop(t);
  (void)alaska_nullcount_map_size();
  scrub_stack();
  // Announce "my garbage is published" and then park, staying alive (and thus a
  // mandatory participant in every collection barrier) until main has verified.
  pthread_barrier_wait(&dropped);
  pthread_barrier_wait(&verified);
  return NULL;
}

// How many of the handles are live with exactly one reference.
__attribute__((noinline)) static int count_referenced(void) {
  int n = 0;
  for (int t = 0; t < NUM_THREADS; t++)
    for (int i = 0; i < HANDLES_PER_THREAD; i++) {
      void *h = (void *)~hidden[t][i];
      n += alaska_is_live_handle(h) && alaska_get_refcount(h) == 1;
    }
  return n;
}

// How many of the handles are still live.
__attribute__((noinline)) static int count_live(void) {
  int n = 0;
  for (int t = 0; t < NUM_THREADS; t++)
    for (int i = 0; i < HANDLES_PER_THREAD; i++) n += alaska_is_live_handle((void *)~hidden[t][i]);
  return n;
}

static unsigned long now_ms(void) { return alaska_timestamp() / 1000000UL; }

int main(void) {
  int baseline = alaska_nullcount_map_size();
  printf("[refcount_collect_mt] %d threads x %d handles; baseline nullcount = %d\n",
      NUM_THREADS, HANDLES_PER_THREAD, baseline);

  pthread_barrier_init(&produced, NULL, NUM_THREADS + 1);
  pthread_barrier_init(&counted, NULL, NUM_THREADS + 1);
  pthread_barrier_init(&dropped, NULL, NUM_THREADS + 1);
  pthread_barrier_init(&verified, NULL, NUM_THREADS + 1);

  pthread_t threads[NUM_THREADS];
  for (int i = 0; i < NUM_THREADS; i++) {
    if (pthread_create(&threads[i], NULL, worker, (void *)(intptr_t)i) != 0) {
      fprintf(stderr, "[refcount_collect_mt] pthread_create failed\n");
      return 1;
    }
  }

  // Wait until all workers have produced their handles, each referenced once:
  // none can be reclaimed yet, so the count is exact. It must be all of them, or
  // the drain below would pass vacuously.
  pthread_barrier_wait(&produced);
  int referenced = count_referenced();
  scrub_stack();
  printf("[refcount_collect_mt] all threads produced; referenced = %d\n", referenced);
  if (referenced != TOTAL_HANDLES) {
    fprintf(stderr,
        "[refcount_collect_mt] FAIL: expected %d referenced handles across threads, "
        "saw %d.\n",
        TOTAL_HANDLES, referenced);
    return 1;
  }

  // Now the workers drop their references, and park on `verified`, alive,
  // holding no live reference to their garbage.
  pthread_barrier_wait(&counted);
  pthread_barrier_wait(&dropped);
  int after = alaska_nullcount_map_size();

  // Wait for the background collector to drain the map back to baseline. Every
  // collection here must stop main + all %d parked workers. We never force a
  // barrier and never hfree -- reclamation is entirely the runtime's doing.
  unsigned long start = now_ms();
  int size = after;
  int live = count_live();
  scrub_stack();
  while ((size > baseline || live > 0) && (now_ms() - start) < DEADLINE_MS) {
    usleep(POLL_MS * 1000);
    size = alaska_nullcount_map_size();
    live = count_live();
    scrub_stack();
  }
  unsigned long elapsed = now_ms() - start;

  int rc = 0;
  if (size > baseline || live > 0) {
    fprintf(stderr,
        "[refcount_collect_mt] FAIL: %d unreferenced handle(s) still uncollected "
        "(%d left on the nullcount map) after %lums with %d live threads -- collector "
        "did not reclaim in time.\n",
        live, size - baseline, elapsed, NUM_THREADS);
    rc = 1;
  } else {
    printf("[refcount_collect_mt] PASS: all %d handles from %d threads reclaimed "
           "within %lums.\n",
        TOTAL_HANDLES, NUM_THREADS, elapsed);
  }

  // Release the workers and shut down cleanly.
  pthread_barrier_wait(&verified);
  for (int i = 0; i < NUM_THREADS; i++) pthread_join(threads[i], NULL);

  pthread_barrier_destroy(&produced);
  pthread_barrier_destroy(&counted);
  pthread_barrier_destroy(&dropped);
  pthread_barrier_destroy(&verified);
  return rc;
}

#endif  // ALASKA_ENABLE_CYCLE_COLLECTION
