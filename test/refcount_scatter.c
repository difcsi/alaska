// A scatter of handles is counted lane by lane: each value it overwrites, one it wrote itself
// under an equal index too, loses one count. One into a local array counts nothing, as any
// store there. Every child is also held by a slot of its own.

#include <alaska.h>
#include <stdio.h>
#include <stdlib.h>

void scatter(void **dst, long *idx, void **src);
void scatter_local(void **first, long *idx, void **src);

__attribute__((noinline)) void use(void **t) { __asm__ volatile("" : : "r"(t) : "memory"); }

#if !ALASKA_ENABLE_REFCOUNT

int main(void) {
  printf("[refcount_scatter] ALASKA_ENABLE_REFCOUNT is off; skipping.\n");
  return 0;
}

#else

extern unsigned long alaska_get_refcount(void *ptr);

static int bad = 0;

static void check(const char *what, void **held, const char *want) {
  for (int i = 0; i < 4; i++) {
    unsigned long c = alaska_get_refcount(held[i]);
    if (c != (unsigned long)(want[i] - '0')) {
      fprintf(stderr, "[refcount_scatter] FAIL: %s: child %d has count %lu, not %c\n", what, i, c, want[i]);
      bad = 1;
    }
  }
}

int main(void) {
  void **volatile was = halloc(4 * sizeof(void *)), **volatile src = halloc(4 * sizeof(void *));
  void **volatile dst = halloc(4 * sizeof(void *));
  long *volatile idx = halloc(4 * sizeof(long));
  for (int i = 0; i < 4; i++) {
    was[i] = halloc(16);
    src[i] = halloc(16);
    dst[i] = was[i];
  }
  check("before", was, "2222");

  for (int i = 0; i < 4; i++) idx[i] = 3 - i;
  scatter_local(was, idx, src);
  check("overwritten in a local array", was, "2222");
  check("written to a local array", src, "1111");

  // Three lanes write dst[0], one dst[1].
  for (int i = 0; i < 4; i++) idx[i] = i == 3;
  scatter(dst, idx, src);
  check("overwritten", was, "1122");
  check("written", src, "1122");
  if (dst[0] != src[2] || dst[1] != src[3] || dst[2] != was[2]) {
    fprintf(stderr, "[refcount_scatter] FAIL: wrong values stored\n");
    bad = 1;
  }

  // A lane whose mask bit is off neither stores nor counts.
  void *kept = src[2];
  src[2] = NULL;
  scatter(dst, idx, src);
  if (alaska_get_refcount(kept) != 0) {
    fprintf(stderr, "[refcount_scatter] FAIL: the last child overwritten has count %lu, not 0\n",
            alaska_get_refcount(kept));
    bad = 1;
  }
  if (dst[0] != src[1] || alaska_get_refcount(src[1]) != 2 || alaska_get_refcount(src[0]) != 1) {
    fprintf(stderr, "[refcount_scatter] FAIL: masked scatter\n");
    bad = 1;
  }

  if (!bad) printf("[refcount_scatter] PASS\n");
  return bad;
}

#endif
