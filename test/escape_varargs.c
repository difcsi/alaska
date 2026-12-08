// escape-varargs: a call to an external varargs function that returns a value (the
// shape of printf, snprintf, open, ioctl) cannot be a statepoint, but the handle of
// its translated argument must still be in the frame's pin set while the library
// runs, in tail position too -- a sibling call would pop the frame first. Without
// it compaction moves the object and the library's later writes are lost.
#include "escape_common.h"

__attribute__((noinline)) static long call(void) {
  long r = escape_vfill(STEPS, g_target);
  return r;
}

__attribute__((noinline)) static int tail_call(void) { return escape_vfill(STEPS, g_target); }

int main(void) {
  setup();
  scrub();
  long r = call();
  if (check("escape-varargs", r)) return 1;
  setup();
  scrub();
  r = tail_call();
  return check("escape-varargs tail", r);
}
