// escape-invoke: in a try block, or with a destructor to run, a library call is an
// invoke, and it must be escaped like a call: the library gets the object's address,
// and the object is held while it runs (the escape's release sits on both edges). A
// function whose only calls are invokes is no "simple" function: it needs a pin set.
#include "escape_common.h"

__attribute__((noinline)) static long call(void) {
  try {
    return escape_fill(g_target, STEPS);
  } catch (...) {
    return -3;
  }
}

static int g_cleanups;
struct Cleanup {
  ~Cleanup() { g_cleanups++; }
};

__attribute__((noinline)) static long call_cleanup(void) {
  Cleanup c;
  return escape_fill(g_target, STEPS);
}

int main(void) {
  setup();
  scrub();
  long r = call();
  if (check("escape-invoke", r)) return 1;
  setup();
  scrub();
  r = call_cleanup();
  return check("escape-invoke cleanup", r);
}
