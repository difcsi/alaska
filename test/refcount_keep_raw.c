// A temporary malloc'd array of handles must take part in refcounting. Keep-raw
// leaves a malloc whose result does not escape its function on the libc allocator:
// the handles stored into it are counted, but libc's free runs no dec-on-free, and
// the first store into each slot decrements whatever stale word libc left there
// (often a handle from an earlier round, possibly live again). See refcount_copy.h
// for the checks; run twice, so the second round's array can be the first's chunk.

#define TEST "refcount_keep_raw"
#include "refcount_copy.h"

#if !ALASKA_ENABLE_REFCOUNT

int main(void) {
  printf("[" TEST "] ALASKA_ENABLE_REFCOUNT is off; skipping.\n");
  return 0;
}

#else

volatile long count = N;

// The children pass through a local array that does not escape: src -> tmp, src
// cleared, a reclaim with tmp as their only holder, tmp -> dst, tmp freed.
__attribute__((noinline)) static void via_tmp(void **dst, void **src) {
  long n = count;
  void **tmp = (void **)malloc(n * sizeof(void *));
  for (long i = 0; i < n; i++) tmp[i] = src[i];
  clear_slots(src, n);
  for (int k = 0; k < 3; k++) {
    scrub_stack();
    alaska_refcount_reclaim();
  }
  int lost = 0;
  for (long i = 0; i < n; i++) lost += !alaska_is_live_handle(CHILD(i));
  if (lost) {
    fprintf(stderr, "[" TEST "] FAIL: %d/%d children held by the array were freed\n", lost, N);
    failures++;
  }
  for (long i = 0; i < n; i++) dst[i] = tmp[i];
  free(tmp);
}

static void **src, **dst;

int main(void) {
  src = (void **)alaska_halloc(N * sizeof(void *));
  dst = (void **)alaska_halloc(N * sizeof(void *));
  for (int round = 0; round < 2; round++) {
    make_children(src, N);
    check_counts("made", 1);
    via_tmp(dst, src);
    alaska_refcount_reclaim();  // drains the deferred free, and its dec-on-free
    check_counts("after the array", 1);
    check_survive("after the array", dst);
    clear_slots(dst, N);
    check_reclaimed("after the array");
  }
  return finish();
}

#endif  // ALASKA_ENABLE_REFCOUNT
