// Handles kept in uintptr_t are counted: built with alaska --refcount-int-stores, and
// without it, where an integer store tagged as a non-pointer type (uintptr_t is
// unsigned long) increments what it stores. See refcount_copy.h for the checks.

#define TEST "refcount_uintptr_copy"
#include "refcount_copy.h"

#if !ALASKA_ENABLE_REFCOUNT

int main(void) {
  printf("[" TEST "] ALASKA_ENABLE_REFCOUNT is off; skipping.\n");
  return 0;
}

#else

__attribute__((noinline)) static void word_copy(uintptr_t *d, uintptr_t *s) { *d = *s; }

static void copy_uintptr(void **dst, void **src, long n) {
  for (long i = 0; i < n; i++) word_copy((uintptr_t *)&dst[i], (uintptr_t *)&src[i]);
}

// A handle that went through an integer: (uintptr_t)p stored as an integer.
__attribute__((noinline)) static void tagged_store(uintptr_t *d, void *p) { *d = (uintptr_t)p; }

static void copy_ptrtoint(void **dst, void **src, long n) {
  for (long i = 0; i < n; i++) tagged_store((uintptr_t *)&dst[i], src[i]);
}

// The loop vectoriser makes its body a store of <4 x i64>.
__attribute__((noinline)) static void copy_words(void **dst, void **src, long n) {
  uintptr_t *d = (uintptr_t *)dst, *s = (uintptr_t *)src;
  for (long i = 0; i < n; i++) d[i] = s[i];
}

static void **src, **dst;

int main(void) {
  src = (void **)halloc(N * sizeof(void *));
  dst = (void **)halloc(N * sizeof(void *));
  run_form("uintptr_t copy", copy_uintptr, src, dst);
  run_form("ptrtoint store", copy_ptrtoint, src, dst);
  run_form("uintptr_t loop", copy_words, src, dst);
  return finish();
}

#endif  // ALASKA_ENABLE_REFCOUNT
