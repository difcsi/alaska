// Integration test: an object gets a type only from its own allocation site. Built through
// allocscc (test/allocscc_test.sh) and run under the liballocs preload. An
// allocation through a function pointer of a size that is no sizeof, right after a struct node's,
// must not have the node's type but be __uninterpreted_byte, as a malloc(len) buffer is. An object
// from a library allocscc never saw has no type. One PASS/FAIL line per form; exits non-zero on any FAIL.
//
// The same file builds the helper library (-DUNTYPED_LIB, the alaska driver alone).
#include <alaska.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(UNTYPED_LIB)

void *ts_untyped_alloc(size_t n) { return malloc(n); }

#else

struct node {
  void *p;
  long n;
};

struct allocator;
struct uniqtype;
struct liballocs_err;
extern struct liballocs_err *__liballocs_get_alloc_info(const void *obj, struct allocator **out_allocator,
    const void **out_alloc_start, unsigned long *out_alloc_size_bytes, struct uniqtype **out_alloc_uniqtype,
    const void **out_alloc_site);
extern const char *__liballocs_uniqtype_name(const struct uniqtype *u);

extern void *ts_untyped_alloc(size_t n);

static int failed;

// The name of the type liballocs has for `h`'s object, NULL for none; liballocs types
// malloc(sizeof (struct node)) as an array of them, __ARR_node.
static const char *type_of(void *h) {
  struct uniqtype *t = NULL;
  __liballocs_get_alloc_info(alaska_translate(h), NULL, NULL, NULL, &t, NULL);
  const char *n = t ? __liballocs_uniqtype_name(t) : NULL;
  if (n && strncmp(n, "__ARR_", 6) == 0) n += 6;
  return n;
}

static void check(const char *form, void *h, const char *want) {
  const char *got = type_of(h);
  int ok = want ? got && strcmp(got, want) == 0 : !got;
  printf("[typed-sites] %s %s", ok ? "PASS:" : "FAIL:", form);
  if (!ok) printf(": type %s (want %s)", got ? got : "(none)", want ? want : "(none)");
  printf("\n");
  if (!ok) failed = 1;
}

static void *(*volatile alloc_fn)(size_t) = malloc;

__attribute__((noinline)) static void sites(int argc) {
  size_t len = 40 + (size_t)argc;
  struct node *obj = malloc(sizeof(struct node));
  // Bites only while this call's return address lands after obj's recorded site, in this function.
  void *ind = alloc_fn(len);
  char *buf = malloc(len);
  check("typed site", obj, "node");
  check("site of a call through a pointer after a typed one", ind, "__uninterpreted_byte");
  check("byte buffer site", buf, "__uninterpreted_byte");
  free(buf);
  free(ind);
  free(obj);
}

__attribute__((noinline)) static void untyped_lib(void) {
  void *p = ts_untyped_alloc(sizeof(struct node));
  check("site in a library allocscc never saw", p, NULL);
  free(p);
}

int main(int argc, char **argv) {
  (void)argv;
  setvbuf(stdout, NULL, _IOLBF, 0);
  sites(argc);
  untyped_lib();
  return failed;
}

#endif
