// Handle copies the optimizer turns into integer loads and stores must be counted.
// InstCombine (in the driver's pre-transform opt -O3) rewrites `*d = *s` of a
// pointer-sized struct as `load i64` / `store i64`, tagged as a pointer access. Each
// such store into heap memory is a new reference. See refcount_copy.h for the checks.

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

static void **src, **dst;

int main(void) {
  src = (void **)halloc(N * sizeof(void *));
  dst = (void **)halloc(N * sizeof(void *));
  run_form("struct copy", copy_struct, src, dst);
  return finish();
}

#endif  // ALASKA_ENABLE_REFCOUNT
