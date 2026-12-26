// Integration test: libalaska's allocation site cache follows libraries as they come and go.
// Built through allocscc and run under the liballocs preload (test/site_cache.sh). A dlopened
// library's constructor allocates before the dlopen wrapper tells liballocs of the library: its
// object must have its site's type all the same, and so must the site's later ones. A library
// loaded where another was unloaded has its allocation site at the same address: its objects must
// have its own type, not the other's, and an object of the other's nobody asked about before must
// have none, not the new one's. One PASS/FAIL line per form; exits non-zero on any FAIL.
//
// The same file builds the libraries (-DSC_NODE=<struct name>), alike but for the type's name.
#include <alaska.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(SC_NODE)

struct SC_NODE {
  long a, b;
};

static void *ctor_node;
// One site, for the constructor and for main. The variable puts the type in the debug info, where
// allocscc looks for it: a sizeof alone does not.
__attribute__((noinline)) void *sc_make(void) {
  struct SC_NODE *n = malloc(sizeof *n);
  n->a = 1;
  return n;
}
__attribute__((constructor)) static void ctor(void) { ctor_node = sc_make(); }
void *sc_ctor_node(void) { return ctor_node; }

#else

#include <dlfcn.h>

#define TRIES 10

struct allocator;
struct uniqtype;
struct liballocs_err;
extern struct liballocs_err *__liballocs_get_alloc_info(const void *obj, struct allocator **out_allocator,
    const void **out_alloc_start, unsigned long *out_alloc_size_bytes, struct uniqtype **out_alloc_uniqtype,
    const void **out_alloc_site);
extern const char *__liballocs_uniqtype_name(const struct uniqtype *u);

static int failed;

static void check(const char *form, void *h, const char *want) {
  struct uniqtype *t = NULL;
  __liballocs_get_alloc_info(alaska_translate(h), NULL, NULL, NULL, &t, NULL);
  const char *got = t ? __liballocs_uniqtype_name(t) : "(none)";
  // liballocs types malloc(sizeof (struct sc_first)) as an array of them.
  if (strncmp(got, "__ARR_", 6) == 0) got += 6;
  int ok = strcmp(got, want) == 0;
  printf("[site-cache] %s %s", ok ? "PASS:" : "FAIL:", form);
  if (!ok) printf(": type %s (want %s)", got, want);
  printf("\n");
  if (!ok) failed = 1;
}

typedef void *(*make_fn)(void);

static void *load(const char *path, make_fn *make, make_fn *ctor_node) {
  void *lib = dlopen(path, RTLD_NOW);
  if (!lib) {
    printf("[site-cache] FAIL: dlopen: %s\n", dlerror());
    exit(1);
  }
  *make = (make_fn)dlsym(lib, "sc_make");
  *ctor_node = (make_fn)dlsym(lib, "sc_ctor_node");
  return lib;
}

static void unload(void *lib, const char *path) {
  dlclose(lib);
  if (dlopen(path, RTLD_NOW | RTLD_NOLOAD)) {
    printf("[site-cache] FAIL: %s is still loaded after dlclose\n", path);
    exit(1);
  }
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  const char *first = argv[1], *second = argv[2];
  make_fn make, make2, ctor_node;

  void *lib = load(first, &make, &ctor_node);
  check("object from a dlopened library's constructor", ctor_node(), "sc_first");
  check("the constructor's site after dlopen", make(), "sc_first");

  // ld.so puts the second where the first was, unless something else took the place.
  for (int i = 0; i < TRIES; i++) {
    void *late = make();  // not asked about while its library is loaded
    unload(lib, first);
    lib = load(second, &make2, &ctor_node);
    if (make2 == make) {
      check("a library loaded where another was: its constructor's object", ctor_node(), "sc_second");
      check("a library loaded where another was: its site after dlopen", make(), "sc_second");
      check("the other's object, first asked about now", late, "(none)");
      return failed;
    }
    unload(lib, second);
    lib = load(first, &make, &ctor_node);
    check("the first library's site, loaded again", make(), "sc_first");
  }
  printf("[site-cache] FAIL: the second library never landed where the first was\n");
  return 1;
}

#endif
