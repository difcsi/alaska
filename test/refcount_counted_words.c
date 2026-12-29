// ALASKA_REFCOUNT_FREE=counted: a free, a store and a copy drop the references an object's stores
// counted, and no others. Each child is held by a slot of `src`, so it has one count more than the object has
// references to it.

#define TEST "refcount_counted_words"
#include "refcount_copy.h"
#include <string.h>

#if !ALASKA_ENABLE_REFCOUNT || !ALASKA_REFCOUNT_COUNTED

int main(void) {
  printf("[" TEST "] ALASKA_REFCOUNT_FREE is not counted; skipping.\n");
  return 0;
}

#else

static void **src;
static void *volatile keep;

// The children as data: written byte by byte, which nothing counts.
__attribute__((noinline)) static void *bytes(void) {
  volatile unsigned char *b = halloc(N * sizeof(void *));
  for (int i = 0; i < N; i++)
    for (int j = 0; j < 8; j++) b[i * 8 + j] = (uintptr_t)CHILD(i) >> (8 * j);
  keep = (void *)b;
  return (void *)b;
}

__attribute__((noinline)) static void overwrite(void **p, void **with, int n) {
  for (int i = 0; i < n; i++) p[i] = with[(i * 7) % n];
}
__attribute__((noinline)) static void overwrite_some(void **p, void **with, int n) {
  for (int i = 0; i < n; i++)
    if (with[i]) p[i] = with[i];
}
__attribute__((noinline)) static void copy(void *d, void *s, size_t n) { memcpy(d, s, n); }
__attribute__((noinline)) static void move(void *d, void *s, size_t n) { memmove(d, s, n); }

// Bytes overwritten by pointers were no references; those are, and are dropped in turn.
__attribute__((noinline)) static void overwritten(void) {
  static void *none[N];
  struct { const char *what; void (*by)(void **, void **, int); } how[] = {
      {"stores", overwrite}, {"stores under a condition", overwrite_some}};
  for (int k = 0; k < 2; k++) {
    void **p = bytes();
    how[k].by(p, src, N);
    check_counts(how[k].what, 2);
    how[k].by(p, src, N);
    check_counts(how[k].what, 2);
    overwrite(p, none, N);
    check_counts(how[k].what, 1);
    hfree(p);
  }
  void **p = bytes();
  copy(p, src, N * sizeof(void *));
  check_counts("a copy", 2);
  copy(p, src, N * sizeof(void *));
  check_counts("a copy", 2);
  copy(p, none, N * sizeof(void *));
  check_counts("a copy of nulls", 1);
  hfree(p);
  wait_reclaim();
  check_counts("overwritten and freed", 1);
}

// Overlapping: [0 1 2 ...] to [0 0 1 2 ...] and back to [0 1 2 ... last last].
__attribute__((noinline)) static void moved_within(void) {
  void **p = halloc(N * sizeof(void *));
  overwrite_some(p, src, N);
  keep = p;
  clear_slots(src, N);  // p's are the only references now
  move(p + 1, p, (N - 1) * sizeof(void *));
  move(p, p + 1, (N - 1) * sizeof(void *));
  int bad = 0;
  for (int i = 0; i < N; i++) bad += alaska_get_refcount(CHILD(i)) != (i == N - 2 ? 2 : i == N - 1 ? 0 : 1);
  if (bad) {
    fprintf(stderr, "[" TEST "] FAIL: moved within an object: %d children miscounted\n", bad);
    failures++;
  }
  make_children(src, N);
  hfree(p);
  wait_reclaim();
}

__attribute__((noinline)) static void as_bytes(void) {
  hfree(bytes());
  wait_reclaim();
  check_counts("freed bytes that look like handles", 1);
}

// The same where an array of pointers was.
__attribute__((noinline)) static void as_bytes_after_pointers(void) {
  for (int round = 0; round < 8; round++) {
    void **p = halloc(N * sizeof(void *));
    for (int i = 0; i < N; i++) p[i] = src[i];
    keep = p;
    hfree(p);
  }
  wait_reclaim();
  as_bytes();
}

__attribute__((noinline)) static void **pointers(int n) {
  void **p = halloc(n * sizeof(void *));
  for (int i = 0; i < n; i++) p[i] = src[i % N];
  keep = p;
  return p;
}

__attribute__((noinline)) static void reallocs(void) {
  void **p = pointers(N);
  p = hrealloc(p, 3 * N * sizeof(void *));
  keep = p;
  check_counts("grown", 2);
  p = hrealloc(p, 100000);  // huge, and back
  keep = p;
  p = hrealloc(p, N * sizeof(void *));
  keep = p;
  wait_reclaim();
  check_counts("huge and back", 2);
  p = hrealloc(p, 8 * sizeof(void *));
  wait_reclaim();
  int bad = 0;
  for (int i = 0; i < N; i++) bad += alaska_get_refcount(CHILD(i)) != (i < 8 ? 2 : 1);
  if (bad) {
    fprintf(stderr, "[" TEST "] FAIL: shrunk: %d children miscounted\n", bad);
    failures++;
  }
  hfree(p);
  wait_reclaim();
  check_counts("reallocated and freed", 1);
}

__attribute__((noinline)) static void huge(void) {
  hfree(pointers(16 * 1024));
  wait_reclaim();
  check_counts("a huge array freed", 1);
}

// Objects of a few pointers, most of them freed, so that barriers move the others.
#define SMALL 20000
__attribute__((noinline)) static void moved(void) {
  static uintptr_t from[SMALL];
  void ***objs = halloc(SMALL / 16 * sizeof(void *));
  keep = objs;
  void ***all = calloc(SMALL, sizeof(void *));
  for (int i = 0; i < SMALL; i++) {
    void **o = halloc(6 * sizeof(void *));
    o[i % 6] = src[i % N];
    all[i] = o;
  }
  for (int i = 0; i < SMALL; i++) {
    if (i % 16) {
      hfree(all[i]);
    } else {
      objs[i / 16] = all[i];
      from[i / 16] = (uintptr_t)alaska_translate(all[i]);
    }
    all[i] = NULL;
  }
  free(all);
  for (int k = 0; k < 4; k++) wait_reclaim();
  int n = 0;
  for (int i = 0; i < SMALL / 16; i++) n += (uintptr_t)alaska_translate(objs[i]) != from[i];
  printf("[" TEST "] %d of %d objects moved\n", n, SMALL / 16);
  for (int i = 0; i < SMALL / 16; i++) hfree(objs[i]);
  hfree(objs);
  for (int k = 0; k < 2; k++) wait_reclaim();
  check_counts("moved objects freed", 1);
}

int main(void) {
  src = halloc(N * sizeof(void *));
  make_children(src, N);
  as_bytes();
  as_bytes_after_pointers();
  overwritten();
  moved_within();
  check_counts("moved within an object, freed", 1);
  reallocs();
  huge();
  moved();
  check_survive("all freed", src);
  clear_slots(src, N);
  check_reclaimed("all freed");
  return finish();
}

#endif
