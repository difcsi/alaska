// Handle copies the optimizer turns into integer loads and stores must be counted.
// InstCombine (in the driver's pre-transform opt -O3) rewrites `*d = *s` of a
// pointer-sized struct as `load i64` / `store i64`; uintptr_t copies are integer
// stores from the start. Each such store into heap memory is a new reference.
// See refcount_copy.h for the checks.

#define TEST "refcount_int_copy"
#include "refcount_copy.h"

#if !ALASKA_ENABLE_REFCOUNT

int main(void) {
  printf("[" TEST "] ALASKA_ENABLE_REFCOUNT is off; skipping.\n");
  return 0;
}

#else

struct box {
  void *p;
};

// One struct assignment per call: an i64 load and store, not vectorised.
__attribute__((noinline)) static void box_copy(struct box *d, struct box *s) { *d = *s; }

static void copy_struct(void **dst, void **src, long n) {
  for (long i = 0; i < n; i++) box_copy((struct box *)&dst[i], (struct box *)&src[i]);
}

__attribute__((noinline)) static void word_copy(uintptr_t *d, uintptr_t *s) { *d = *s; }

static void copy_uintptr(void **dst, void **src, long n) {
  for (long i = 0; i < n; i++) word_copy((uintptr_t *)&dst[i], (uintptr_t *)&src[i]);
}

// A handle that went through an integer: (uintptr_t)p stored as an integer.
__attribute__((noinline)) static void tagged_store(uintptr_t *d, void *p) { *d = (uintptr_t)p; }

static void copy_ptrtoint(void **dst, void **src, long n) {
  for (long i = 0; i < n; i++) tagged_store((uintptr_t *)&dst[i], src[i]);
}

static void **src, **dst;

int main(void) {
  src = (void **)alaska_halloc(N * sizeof(void *));
  dst = (void **)alaska_halloc(N * sizeof(void *));
  run_form("struct copy", copy_struct, src, dst);
  run_form("uintptr_t copy", copy_uintptr, src, dst);
  run_form("ptrtoint store", copy_ptrtoint, src, dst);
  return finish();
}

#endif  // ALASKA_ENABLE_REFCOUNT
