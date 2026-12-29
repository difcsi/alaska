// Built with -fno-strict-aliasing, a store through a double * may change a long read
// back through a long *. The driver keeps clang's !tbaa (the refcount barriers read
// it) and must keep opt and llc from using it.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

__attribute__((noinline)) long pun(long *l, double *d) {
  *l = 1;
  *d = 2.0;
  return *l;
}

int main(void) {
  long *x = malloc(sizeof(long));
  double two = 2.0;
  long want;
  memcpy(&want, &two, sizeof want);
  long got = pun(x, (double *)x);
  if (got != want) {
    printf("[no_strict_aliasing] FAIL: read back %#lx, want %#lx\n", got, want);
    return 1;
  }
  printf("[no_strict_aliasing] PASS\n");
  return 0;
}
