// The library for the escape tests: built with plain cc, not alaska, so all it
// ever sees is what a call hands it. Each function writes 1..n to p[0..n-1],
// sleeping between writes so barriers run (and compaction could move the object)
// while it holds the address. A handle (sign bit set) is refused with -1 instead
// of faulting on it: alaska did not translate the argument.
#include <stdarg.h>
#include <stdint.h>
#include <unistd.h>

static long fill_raw(char *p, int n) {
  if ((intptr_t)p < 0) return -1;
  for (int i = 0; i < n; i++) {
    p[i] = (char)(i + 1);
    usleep(25 * 1000);
  }
  return n;
}

// Varargs and a result, as printf, snprintf, open and ioctl.
int escape_vfill(int n, ...) {
  va_list ap;
  va_start(ap, n);
  char *p = va_arg(ap, char *);
  va_end(ap);
  return (int)fill_raw(p, n);
}

long escape_fill(char *p, int n) { return fill_raw(p, n); }

// Shims that take handles: 1 for a handle, 0 for an address.
int escape_shim(void *p) { return (intptr_t)p < 0; }
int escape_plain(void *p) { return (intptr_t)p < 0; }

struct escape_big { long v[8]; };
// The struct is copied to the stack, the pointer is not touched.
long escape_shim_byval(struct escape_big b, void *p) { return (intptr_t)p < 0 ? b.v[0] + b.v[7] : -1; }
