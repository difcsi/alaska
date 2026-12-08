// escape-indirect: a call through a function pointer reaches either a library, which
// must get the object's address and have the object held while it runs (varargs too),
// or code alaska compiled, which must get the handle -- simple functions as well as
// tracked ones.
#include "escape_common.h"

__attribute__((noinline)) static long managed_simple(char *p, int n) { return p == g_target ? n : -2; }

__attribute__((noinline)) static long managed_tracked(char *p, int n) {
  usleep(1);
  return p == g_target ? n : -2;
}

long (*volatile g_fill)(char *, int) = escape_fill;
int (*volatile g_vfill)(int, ...) = escape_vfill;
long (*volatile g_simple)(char *, int) = managed_simple;
long (*volatile g_tracked)(char *, int) = managed_tracked;

__attribute__((noinline)) static long call(long (*volatile *fp)(char *, int)) { return (*fp)(g_target, STEPS); }
__attribute__((noinline)) static long call_varargs(void) { return g_vfill(STEPS, g_target); }

int main(void) {
  setup();
  if (call(&g_simple) != STEPS || call(&g_tracked) != STEPS) {
    printf("[escape-indirect] FAIL: code alaska compiled got an address, not the handle\n");
    return 1;
  }
  scrub();
  long r = call(&g_fill);
  if (check("escape-indirect", r)) return 1;
  setup();
  scrub();
  r = call_varargs();
  return check("escape-indirect varargs", r);
}
