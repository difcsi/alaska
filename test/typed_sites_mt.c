// Integration test: an allocation site's layout is published whole. Four threads, started
// together, make the first allocations from one site; after each, libalaska's layout of the
// object is either none (not yet published) or the pair's whole (16 bytes, map 0b01), never a
// torn one; after the joins every object's is whole. Built through allocscc
// (test/allocscc_test.sh) and run under the liballocs preload, in a typed-free build only.
#include <alaska.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define THREADS 4
#define OBJECTS 1000

struct pair {
  void *p;
  long n;
};

// As runtime/include/alaska/typed_layout.h, which is not installed.
struct alaska_type_layout {
  uint32_t elem_bytes, tail_elem_bytes;
  const uint64_t *elem_map, *tail_map;
  uint64_t elem_inline, tail_inline;
  uint8_t elem_has_pointers, tail_has_pointers, is_array;
};
extern const struct alaska_type_layout *alaska_typed_layout_of(void *backing_base);

static pthread_barrier_t start;
static struct pair *objs[THREADS][OBJECTS];
static int torn[THREADS], none[THREADS];

// Whole, none (0), or torn (-1).
static int layout(void *h) {
  const struct alaska_type_layout *l = alaska_typed_layout_of(alaska_translate(h));
  if (!l) return 0;
  return l->elem_bytes == sizeof(struct pair) && !l->tail_elem_bytes && l->elem_map && l->elem_map[0] == 0x1 && l->elem_has_pointers ? 1 : -1;
}

// The one site.
__attribute__((noinline)) static struct pair *alloc_pair(void) { return malloc(sizeof(struct pair)); }

static void *worker(void *arg) {
  int t = (int)(intptr_t)arg;
  pthread_barrier_wait(&start);
  for (int i = 0; i < OBJECTS; i++) {
    objs[t][i] = alloc_pair();
    int k = layout(objs[t][i]);
    if (k < 0) torn[t]++;
    if (k == 0) none[t]++;
  }
  return NULL;
}

int main(void) {
  setvbuf(stdout, NULL, _IOLBF, 0);
#if !ALASKA_REFCOUNT_FREE_TYPED
  printf("[typed-sites-mt] ALASKA_REFCOUNT_FREE is not typed: skipping.\n");
  return 0;
#else
  pthread_t th[THREADS];
  pthread_barrier_init(&start, NULL, THREADS);
  for (int t = 0; t < THREADS; t++) pthread_create(&th[t], NULL, worker, (void *)(intptr_t)t);
  for (int t = 0; t < THREADS; t++) pthread_join(th[t], NULL);

  int failed = 0, n_torn = 0, n_none = 0, after = 0;
  for (int t = 0; t < THREADS; t++) {
    n_torn += torn[t];
    n_none += none[t];
    for (int i = 0; i < OBJECTS; i++) after += layout(objs[t][i]) != 1;
  }
  printf("[typed-sites-mt] %s no torn layout while racing (%d none yet)\n", n_torn ? "FAIL:" : "PASS:", n_none);
  printf("[typed-sites-mt] %s every layout whole after the joins", after ? "FAIL:" : "PASS:");
  if (after) printf(": %d not", after);
  printf("\n");
  failed = n_torn || after;
  for (int t = 0; t < THREADS; t++)
    for (int i = 0; i < OBJECTS; i++) free(objs[t][i]);
  return failed;
#endif
}
