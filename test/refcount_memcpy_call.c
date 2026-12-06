// Copies through calls to the libc copy functions must be counted. Built twice:
// with -fno-builtin the calls stay calls (memcpy to the stub's, the others to
// libc's), and with -D_FORTIFY_SOURCE=2 -O2 they become __memcpy_chk and kin where
// the destination's size is known. In both, the compiler wraps the call in a GC
// statepoint before the refcount passes run. See refcount_copy.h for the checks.

#define _GNU_SOURCE
#define TEST "refcount_memcpy_call"
#include "refcount_copy.h"
#include <string.h>
#include <strings.h>

#if !ALASKA_ENABLE_REFCOUNT

int main(void) {
  printf("[" TEST "] ALASKA_ENABLE_REFCOUNT is off; skipping.\n");
  return 0;
}

#else

// The length, unknown to the compiler: the calls stay calls.
volatile long words = 1;

static inline void copy_memcpy(void **dst, void **src, long n) {
  memcpy(dst, src, n * words * sizeof(void *));
}

static inline void copy_memmove(void **dst, void **src, long n) {
  memmove(dst, src, n * words * sizeof(void *));
}

static inline void copy_mempcpy(void **dst, void **src, long n) {
  mempcpy(dst, src, n * words * sizeof(void *));
}

static inline void copy_bcopy(void **dst, void **src, long n) {
  bcopy(src, dst, n * words * sizeof(void *));
}

int main(void) {
  void **src = (void **)malloc(N * sizeof(void *));
  void **dst = (void **)malloc(N * sizeof(void *));
  memset(src, 0, N * sizeof(void *));
  memset(dst, 0, N * sizeof(void *));
  run_form("memcpy", copy_memcpy, src, dst);
  run_form("memmove", copy_memmove, src, dst);
  run_form("mempcpy", copy_mempcpy, src, dst);
  run_form("bcopy", copy_bcopy, src, dst);
  free(src);
  free(dst);
  return finish();
}

#endif  // ALASKA_ENABLE_REFCOUNT
