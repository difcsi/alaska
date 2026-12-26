// A realloc that shrinks an array of handles frees the part it cuts off, so each child there
// loses the count its store took, and the children kept don't. Every child is also held by a
// second array: 2 references before, 1 (cut) or 2 (kept) after.

#include <alaska.h>
#include <stdio.h>
#include <stdlib.h>

#if !ALASKA_ENABLE_REFCOUNT

int main(void) {
  printf("[refcount_realloc_shrink] ALASKA_ENABLE_REFCOUNT is off; skipping.\n");
  return 0;
}

#else

extern unsigned long alaska_get_refcount(void *ptr);

static int shrink(const char *what, size_t from, size_t to) {
  size_t n = from / sizeof(void *), keep = to / sizeof(void *);
  void **volatile a = halloc(from);
  void **volatile hold = halloc(from);
  for (size_t i = 0; i < n; i++) {
    void *child = halloc(16);
    a[i] = child;
    hold[i] = child;
  }
  a = hrealloc(a, to);

  size_t bad = 0;
  for (size_t i = 0; i < n; i++) {
    unsigned long c = alaska_get_refcount(hold[i]), want = i < keep ? 2 : 1;
    if (c != want && bad++ == 0)
      fprintf(stderr, "[refcount_realloc_shrink] FAIL: %s: child %zu of %zu (%zu kept) has count %lu, not %lu\n",
              what, i, n, keep, c, want);
    if (i < keep && a[i] != hold[i]) bad++;
  }
  hfree(a);
  hfree(hold);
  return bad != 0;
}

int main(void) {
  int bad = 0;
  bad |= shrink("handle to handle", 1024, 64);
  bad |= shrink("handle to handle, one word", 128, 120);
  bad |= shrink("handle to handle, cut mid-word", 128, 60);
  bad |= shrink("huge to handle", 96 * 1024, 64);
  bad |= shrink("huge to huge", 192 * 1024, 96 * 1024);
  if (!bad) printf("[refcount_realloc_shrink] PASS\n");
  return bad;
}

#endif
