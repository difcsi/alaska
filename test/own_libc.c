// A program may define a libc function the alaska stub defines too (strchr,
// strlen): its calls go to its own, and the stub's functions (strdup) keep
// calling the stub's. Built with -fno-builtin, so the calls stay calls.
#include <stdlib.h>
#include <string.h>

static int calls;

char *strchr(const char *s, int c) {
  calls++;
  for (; *s != (char)c; s++)
    if (!*s) return 0;
  return (char *)s;
}

size_t strlen(const char *s) {
  size_t n = 0;
  calls++;
  while (s[n]) n++;
  return n;
}

int main(int argc, char **argv) {
  const char *s = argc > 0 ? argv[0] : "x";
  if (strlen(s) == 0 || strchr(s, s[0]) != s || calls != 2) return 1;
  char *d = strdup(s);
  if (!d || strcmp(d, s) != 0 || calls != 2) return 2;
  free(d);
  return 0;
}
