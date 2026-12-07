// A byte copy that starts off the 8-byte grid must count the handles it moves. C++
// copy constructors memcpy a run of members from the first trivially copyable one,
// and partial struct copies do the same in C: here `memcpy(&d->a, &s->a, 12)` copies
// the int at offset 4 and the handle at offset 8. A scan in 8-byte steps from the
// copy's start reads the words at 4 and 12 and never the handle; the destination's
// dec-on-free later finds it on the grid and decrements it. See refcount_copy.h for
// the checks.

#define TEST "refcount_unaligned_copy"
#include "refcount_copy.h"
#include <stddef.h>
#include <string.h>

#if !ALASKA_ENABLE_REFCOUNT

int main(void) {
  printf("[" TEST "] ALASKA_ENABLE_REFCOUNT is off; skipping.\n");
  return 0;
}

#else

struct S {
  int n;
  int a;
  void *p;
};

// The length, unknown to the compiler: the copy stays a copy.
volatile long tail = sizeof(struct S) - offsetof(struct S, a);

static struct S *src, *dst;

__attribute__((noinline)) static void make(void) {
  for (int i = 0; i < N; i++) {
    long *c = (long *)alaska_halloc(2 * sizeof(long));
    c[0] = MAGIC | i;
    src[i].a = i;
    src[i].p = c;
    hidden[i] = ~(uintptr_t)c;
  }
}

__attribute__((noinline)) static void copy_tails(struct S *d, struct S *s) {
  for (int i = 0; i < N; i++) memcpy(&d[i].a, &s[i].a, tail);
}

__attribute__((noinline)) static void clear(struct S *v) {
  for (int i = 0; i < N; i++) *(void *volatile *)&v[i].p = NULL;
}

__attribute__((noinline)) static void check_held(const char *what) {
  for (int k = 0; k < 3; k++) {
    scrub_stack();
    alaska_refcount_reclaim();
  }
  int lost = 0;
  for (int i = 0; i < N; i++) {
    long *c = (long *)dst[i].p;
    if (!alaska_is_live_handle(CHILD(i)) || c != CHILD(i) || c[0] != (MAGIC | i)) lost++;
  }
  if (lost) {
    fprintf(stderr, "[" TEST "] FAIL %s: %d/%d children reachable through the copy were freed\n",
        what, lost, N);
    failures++;
  }
}

int main(void) {
  src = (struct S *)alaska_halloc(N * sizeof(struct S));
  dst = (struct S *)alaska_halloc(N * sizeof(struct S));
  for (int round = 0; round < 2; round++) {
    // Round 2 copies over the handles round 1 left in dst: those must be dec'd.
    make();
    check_counts("made", 1);
    copy_tails(dst, src);
    check_counts("copied", 2);
    clear(src);
    check_held("copied");
  }
  clear(dst);
  check_reclaimed("cleared");
  return finish();
}

#endif  // ALASKA_ENABLE_REFCOUNT
