// escape-handles: a library function declared ALASKA_TAKES_HANDLES gets the handle, any
// other the address; a struct passed by value is copied either way.
#include <alaska.h>
#include <stdio.h>
#include <stdlib.h>

struct escape_big { long v[8]; };
int escape_shim(void *p) ALASKA_TAKES_HANDLES;
int escape_plain(void *p);
long escape_shim_byval(struct escape_big b, void *p) ALASKA_TAKES_HANDLES;

struct escape_big *volatile g_big;

static int expect(const char *what, long got, long want) {
  if (got == want) return 0;
  printf("[escape-handles] FAIL: %s: got %ld, want %ld\n", what, got, want);
  return 1;
}

int main(void) {
  struct escape_big *b = g_big = malloc(sizeof *b);
  b->v[0] = 3;
  b->v[7] = 4;
  int bad = expect("a function that takes handles", escape_shim(g_big), 1);
  bad |= expect("a function that does not", escape_plain(g_big), 0);
  bad |= expect("a struct by value", escape_shim_byval(*g_big, g_big), 7);
  if (!bad) printf("[escape-handles] PASS\n");
  return bad;
}
