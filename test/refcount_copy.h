// Harness for the refcount copy tests (refcount_int_copy.c, refcount_vector_copy.c,
// refcount_memcpy_call.c, refcount_keep_raw.c): N children, each referenced from one
// heap slot of `src`, are copied into `dst` by the form under test. Then:
//   (a) each child's refcount is exactly 2 (src + dst);
//   (b) with src cleared, the children, reachable only through dst, survive several
//       reclaims with their contents intact;
//   (c) with dst cleared too, every child is reclaimed.
// Children are kept complemented in `hidden`, so no stack, register or global scan
// takes them for roots; the containers are in globals, so they stay present. Every
// reclaim is an explicit alaska_refcount_reclaim (the periodic barrier may add more:
// a counted child is never reclaimed, whenever it runs).

#include <alaska.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef TEST
#define TEST "refcount_copy"
#endif

#if ALASKA_ENABLE_REFCOUNT

#define N 64
#define MAGIC 0x5eed000000000000L

static uintptr_t hidden[N];
static int failures;

#define CHILD(i) ((void *)~hidden[i])

// Overwrite the stack below main with non-handle words.
__attribute__((noinline)) static void scrub_stack(void) {
  volatile uintptr_t buf[2048];
  for (int i = 0; i < 2048; i++) buf[i] = (uintptr_t)i;
  (void)buf[0];  // a use, for gcc's -Wunused-but-set-variable
}

// n children, each stored (a counted pointer store) into slots[i].
__attribute__((noinline)) static void make_children(void **slots, int n) {
  for (int i = 0; i < n; i++) {
    long *c = (long *)alaska_halloc(2 * sizeof(long));
    if (c == NULL) {
      fprintf(stderr, "[" TEST "] halloc failed\n");
      exit(1);
    }
    c[0] = MAGIC | i;
    slots[i] = c;
    hidden[i] = ~(uintptr_t)c;
  }
}

// Clear n slots with counted pointer stores (volatile: no memset).
__attribute__((noinline)) static void clear_slots(void **slots, int n) {
  for (int i = 0; i < n; i++) *(void *volatile *)&slots[i] = NULL;
}

__attribute__((noinline)) static void check_counts(const char *what, unsigned long want) {
  int bad = 0;
  for (int i = 0; i < N; i++) {
    unsigned long rc = alaska_get_refcount(CHILD(i));
    if (rc != want) {
      if (bad < 3) fprintf(stderr, "[" TEST "] %s: child %d refcount %lu, want %lu\n", what, i, rc, want);
      bad++;
    }
  }
  if (bad) {
    fprintf(stderr, "[" TEST "] FAIL %s: %d/%d children miscounted\n", what, bad, N);
    failures++;
  }
}

// The children, held only by `slots`, survive three reclaims.
__attribute__((noinline)) static void check_survive(const char *what, void **slots) {
  for (int k = 0; k < 3; k++) {
    scrub_stack();
    alaska_refcount_reclaim();
  }
  int lost = 0;
  for (int i = 0; i < N; i++) {
    long *c = (long *)slots[i];
    if (!alaska_is_live_handle(CHILD(i)) || c != CHILD(i) || c[0] != (MAGIC | i)) lost++;
  }
  if (lost) {
    fprintf(stderr, "[" TEST "] FAIL %s: %d/%d children reachable through the copy were freed\n",
        what, lost, N);
    failures++;
  }
}

__attribute__((noinline)) static int count_live(void) {
  int n = 0;
  for (int i = 0; i < N; i++) n += alaska_is_live_handle(CHILD(i));
  return n;
}

// With every reference gone, all children are reclaimed (a few tries, in case a
// stale copy sat on the stack or in a register at the first).
__attribute__((noinline)) static void check_reclaimed(const char *what) {
  int live = N;
  for (int k = 0; k < 10 && live > 0; k++) {
    scrub_stack();
    alaska_refcount_reclaim();
    live = count_live();
  }
  if (live) {
    fprintf(stderr, "[" TEST "] FAIL %s: %d/%d unreferenced children were not reclaimed\n", what,
        live, N);
    failures++;
  }
}

// The whole sequence for one copy form: `copy(dst, src, N)` must leave dst holding
// the children src holds. Inlined, so a copy function the caller names inlines too,
// where the containers' allocations are in sight (_FORTIFY_SOURCE needs their size).
__attribute__((always_inline)) static inline void run_form(
    const char *what, void (*copy)(void **, void **, long), void **src, void **dst) {
  make_children(src, N);
  check_counts(what, 1);
  copy(dst, src, N);
  check_counts(what, 2);
  clear_slots(src, N);
  check_survive(what, dst);
  clear_slots(dst, N);
  check_reclaimed(what);
}

static int finish(void) {
  if (failures) {
    fprintf(stderr, "[" TEST "] FAIL: %d check(s) failed\n", failures);
    return 1;
  }
  printf("[" TEST "] PASS\n");
  return 0;
}

#endif  // ALASKA_ENABLE_REFCOUNT
