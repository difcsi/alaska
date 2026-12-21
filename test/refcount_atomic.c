// An atomic store of a handle must be counted, and its decrement must be of the
// value it actually replaced: two threads storing into one slot each read the old
// value before they store, and both decrement the same one, unless the store and
// the read are one exchange. (clang stores a pointer atomically as an i64, which the
// pointer store design counts only under --refcount-int-stores.) See refcount_copy.h
// for the checks. (Exchanges, compare-exchanges and atomic
// read-modify-writes on a heap slot are not translated yet: they fault.)

#define TEST "refcount_atomic"
#include "refcount_copy.h"

#if !ALASKA_ENABLE_REFCOUNT

int main(void) {
  printf("[" TEST "] ALASKA_ENABLE_REFCOUNT is off; skipping.\n");
  return 0;
}

#else

#include <pthread.h>

__attribute__((noinline)) static void copy_store(void **dst, void **src, long n) {
  for (long i = 0; i < n; i++) __atomic_store_n(&dst[i], src[i], __ATOMIC_SEQ_CST);
}

#define RACE_STORES 200000

static void **src, **dst, **slot;
static pthread_barrier_t start;

// Store child t (0 or 1) into the one shared slot, over and over. The child is read
// from src, as a pointer: CHILD() rebuilds it from a long, which a store design may take
// for integer data and leave uncounted.
static void *racer(void *arg) {
  long t = (long)arg;
  void *c = src[t];
  pthread_barrier_wait(&start);
  for (int i = 0; i < RACE_STORES; i++) __atomic_store_n(slot, c, __ATOMIC_SEQ_CST);
  return NULL;
}

// Children 0 and 1, each also held by src, race to the slot: at the end the one in
// the slot has refcount 2, the other 1.
__attribute__((noinline)) static void race(void) {
  make_children(src, N);
  pthread_barrier_init(&start, NULL, 2);
  pthread_t a, b;
  pthread_create(&a, NULL, racer, (void *)0L);
  pthread_create(&b, NULL, racer, (void *)1L);
  pthread_join(a, NULL);
  pthread_join(b, NULL);
  int in = *slot == CHILD(0) ? 0 : 1;
  unsigned long rin = alaska_get_refcount(CHILD(in)), rout = alaska_get_refcount(CHILD(1 - in));
  if (rin != 2 || rout != 1) {
    fprintf(stderr, "[" TEST "] FAIL racing atomic stores: refcounts %lu (in the slot) and %lu, want 2 and 1\n",
        rin, rout);
    failures++;
  }
  clear_slots(slot, 1);
  clear_slots(src, N);
  check_reclaimed("racing atomic stores");
}

int main(void) {
  src = (void **)halloc(N * sizeof(void *));
  dst = (void **)halloc(N * sizeof(void *));
  slot = (void **)halloc(sizeof(void *));
  run_form("store", copy_store, src, dst);
  race();
  return finish();
}

#endif  // ALASKA_ENABLE_REFCOUNT
