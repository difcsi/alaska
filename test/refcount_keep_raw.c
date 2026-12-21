// A temporary malloc'd array of handles must take part in refcounting. Keep-raw
// leaves a malloc whose result does not escape its function on the libc allocator:
// the handles stored into it are counted, but libc's free runs no dec-on-free, and
// the first store into each slot decrements whatever stale word libc left there
// (often a handle from an earlier round, possibly live again). See refcount_copy.h
// for the checks; each form runs twice, so the second array can be the first's chunk.
// The same with the handles kept as uintptr_t (stores tagged "long"), where integer
// stores are counted: in ALASKA_REFCOUNT_STORE_DESIGN a, or built with
// --refcount-int-stores (and -DREFCOUNT_INT_STORES).

#define TEST "refcount_keep_raw"
#include "refcount_copy.h"

#if !ALASKA_ENABLE_REFCOUNT

int main(void) {
  printf("[" TEST "] ALASKA_ENABLE_REFCOUNT is off; skipping.\n");
  return 0;
}

#else

volatile long count = N;

#if ALASKA_REFCOUNT_STORE_DESIGN_A || REFCOUNT_INT_STORES
#define INT_ROUNDS 1
#else
#define INT_ROUNDS 0
#endif

// The children pass through a local array that does not escape: src -> tmp, src
// cleared, a reclaim with tmp as their only holder, tmp -> dst, tmp freed.
__attribute__((noinline)) static void via_tmp(void **dst, void **src) {
  long n = count;
  void **tmp = (void **)malloc(n * sizeof(void *));
  for (long i = 0; i < n; i++) tmp[i] = src[i];
  clear_slots(src, n);
  for (int k = 0; k < 3; k++) wait_reclaim();
  int lost = 0;
  for (long i = 0; i < n; i++) lost += !child_live(i);
  if (lost) {
    fprintf(stderr, "[" TEST "] FAIL: %d/%d children held by the array were freed\n", lost, N);
    failures++;
  }
  for (long i = 0; i < n; i++) dst[i] = tmp[i];
  free(tmp);
}

// The same through an array of uintptr_t.
__attribute__((noinline)) static void via_int(void **dst, void **src) {
  long n = count;
  uintptr_t *tmp = (uintptr_t *)malloc(n * sizeof(uintptr_t));
  for (long i = 0; i < n; i++) tmp[i] = (uintptr_t)src[i];
  clear_slots(src, n);
  for (int k = 0; k < 3; k++) wait_reclaim();
  int lost = 0;
  for (long i = 0; i < n; i++) lost += !child_live(i);
  if (lost) {
    fprintf(stderr, "[" TEST "] FAIL: %d/%d children held by the uintptr_t array were freed\n", lost, N);
    failures++;
  }
  for (long i = 0; i < n; i++) dst[i] = (void *)tmp[i];
  free(tmp);
}

static void **src, **dst;

int main(void) {
  src = (void **)halloc(N * sizeof(void *));
  dst = (void **)halloc(N * sizeof(void *));
  for (int round = 0; round < 4; round++) {
    int ints = round & 1;
    if (ints && !INT_ROUNDS) continue;
    const char *what = ints ? "after the uintptr_t array" : "after the array";
    make_children(src, N);
    check_counts("made", 1);
    (ints ? via_int : via_tmp)(dst, src);
    wait_reclaim();  // drains the deferred free, and its dec-on-free
    check_counts(what, 1);
    check_survive(what, dst);
    clear_slots(dst, N);
    check_reclaimed(what);
  }
  return finish();
}

#endif  // ALASKA_ENABLE_REFCOUNT
