// Handle copies the vectorisers turn into vector stores must be counted. The
// driver's pre-transform opt -O3 runs the loop vectoriser (a pointer-copy loop's
// body becomes `store <4 x ptr>`), and the SLP vectoriser (two adjacent pointer
// fields copied together become `store <2 x ptr>`). uintptr_t loops give vectors of
// i64. A conditional copy loop becomes a masked store on AVX2 hosts. See
// refcount_copy.h for the checks.

#define TEST "refcount_vector_copy"
#include "refcount_copy.h"

#if !ALASKA_ENABLE_REFCOUNT

int main(void) {
  printf("[" TEST "] ALASKA_ENABLE_REFCOUNT is off; skipping.\n");
  return 0;
}

#else

__attribute__((noinline)) static void copy_loop(void **dst, void **src, long n) {
  for (long i = 0; i < n; i++) dst[i] = src[i];
}

__attribute__((noinline)) static void copy_reverse(void **dst, void **src, long n) {
  for (long i = 0; i < n; i++) dst[n - 1 - i] = src[n - 1 - i];
}

__attribute__((noinline)) static void copy_words(void **dst, void **src, long n) {
  uintptr_t *d = (uintptr_t *)dst, *s = (uintptr_t *)src;
  for (long i = 0; i < n; i++) d[i] = s[i];
}

struct pair {
  void *a, *b;
};

// Not static: argument promotion would split it into scalar stores.
__attribute__((noinline)) void pair_copy(struct pair *d, struct pair *s) {
  d->a = s->a;
  d->b = s->b;
}

static void copy_pairs(void **dst, void **src, long n) {
  for (long i = 0; i + 1 < n; i += 2) pair_copy((struct pair *)&dst[i], (struct pair *)&src[i]);
}

// A conditional copy: with AVX2 (alaska-config passes -march=native) the loop
// vectoriser makes it a masked store, llvm.masked.store <4 x ptr>.
__attribute__((noinline)) static void cond_loop(void **restrict dst, void **restrict src,
    int *restrict cond, long n) {
  for (long i = 0; i < n; i++)
    if (cond[i]) dst[i] = src[i];
}

static int *cond;

static void copy_cond(void **dst, void **src, long n) { cond_loop(dst, src, cond, n); }

static void **src, **dst;

int main(void) {
  src = (void **)alaska_halloc(N * sizeof(void *));
  dst = (void **)alaska_halloc(N * sizeof(void *));
  run_form("pointer loop", copy_loop, src, dst);
  run_form("reverse loop", copy_reverse, src, dst);
  run_form("uintptr_t loop", copy_words, src, dst);
  run_form("pair copy", copy_pairs, src, dst);
  cond = (int *)alaska_halloc(N * sizeof(int));
  for (int i = 0; i < N; i++) cond[i] = 1;
  run_form("conditional loop", copy_cond, src, dst);
  return finish();
}

#endif  // ALASKA_ENABLE_REFCOUNT
