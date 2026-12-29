// Memory that libc allocated and compiled code frees, resizes or asks the size of.
#define _GNU_SOURCE
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define ROUNDS 1000

static char *volatile large;
static int failures = 0;
#define CHECK(x)                                                  \
  do {                                                            \
    if (!(x)) failures++, fprintf(stderr, "FAILED: %s\n", #x);    \
  } while (0)

static size_t in_use(void) {
  struct mallinfo2 mi = mallinfo2();
  return mi.uordblks + mi.hblkhd;
}

__attribute__((noinline)) static char *print(int width) {
  char *p = NULL;
  return asprintf(&p, "%*d", width, 1) < 0 ? NULL : p;
}

int main(void) {
  size_t before = in_use();
  for (int i = 0; i < ROUNDS; i++) free(print(10000));
  CHECK(in_use() < before + 1000000);

  // One that libc maps.
  before = in_use();
  for (int i = 0; i < 10; i++) free(print(1000000));
  CHECK(in_use() < before + 1000000);

  before = in_use();
  for (int i = 0; i < ROUNDS; i++) CHECK(realloc(print(10000), 0) == NULL);
  CHECK(in_use() < before + 1000000);

  char *p = print(10000);
  CHECK(malloc_usable_size(p) >= 10001);
  p = realloc(p, 20000);
  CHECK(malloc_usable_size(p) >= 20000);
  CHECK(strlen(p) == 10000);
  free(p);
  CHECK(malloc_usable_size(NULL) == 0);

  // Not libc's, though no handle: a library returns the address behind the one it got.
  p = getcwd(malloc(4096), 4096);
  CHECK(p != NULL);
  free(p);

  // Large ones have no handle either.
  large = malloc(1000000);
  CHECK(malloc_usable_size(large) == 1000000);
  free(large);

  if (failures == 0) printf("free_foreign: ok\n");
  return failures != 0;
}
