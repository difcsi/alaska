// Integration test: an object gets a type only from its own allocation site. Built through
// allocscc (test/allocscc_test.sh) and run under the liballocs preload. An
// allocation through a function pointer of a size that is no sizeof, right after a struct node's,
// must not have the node's type but be __uninterpreted_byte, as a malloc(len) buffer is. An object
// from a library allocscc never saw has no type. One PASS/FAIL line per form; exits non-zero on any FAIL.
//
// In a typed-free build (ALASKA_REFCOUNT_FREE_TYPED) libalaska also has each typed object's
// layout, from its trailer: a node's and a huge array of nodes' (no handle) is the node's, a
// char array's marks nothing, the others have none (one whose type is too big to lay out is
// warned of). Each object is then counted as the free
// will (alaska_typed_free_typed/_untyped), which warns once of the untyped. allocscc's guesses are
// not taken for types: a size with no sizeof (__uninterpreted_byte) has none, nor one that adds the
// sizeofs of two types, unless the first ends in an array of the second; and offsetof (T, m) + n is
// one T, not an array of them. A realloc'd object has the realloc's type, or none. A
// library's unload takes nothing from the other sites. Run with
// `no-preload` (liballocs not loaded): no object has a type, nor a layout.
//
// The same file builds the helper library (-DUNTYPED_LIB, the alaska driver alone).
#include <alaska.h>
#include <stddef.h>
#include <stdint.h>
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

struct off {
  void *p;
  long n;
  char data[8];
};

struct flex {
  long n;
  void *p;
  struct node *tail[];
};

struct hack {
  long n;
  void *p;
  struct node *tail[1];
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
static int no_preload;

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
  if (no_preload) want = NULL;
  const char *got = type_of(h);
  int ok = want ? got && strcmp(got, want) == 0 : !got;
  printf("[typed-sites] %s %s", ok ? "PASS:" : "FAIL:", form);
  if (!ok) printf(": type %s (want %s)", got ? got : "(none)", want ? want : "(none)");
  printf("\n");
  if (!ok) failed = 1;
}

#if ALASKA_REFCOUNT_FREE_TYPED
// As runtime/include/alaska/typed_layout.h, which is not installed.
struct alaska_type_layout {
  uint32_t elem_bytes, tail_elem_bytes;
  const uint64_t *elem_map, *tail_map;
  uint64_t elem_inline, tail_inline;
  uint8_t elem_has_pointers, tail_has_pointers, is_array;
};
extern const struct alaska_type_layout *alaska_typed_layout_of(void *backing_base);
extern void alaska_typed_free_typed(void);
extern void alaska_typed_free_untyped(void);

// libalaska's layout of `h`'s object: elem bytes, word 0 of the map (all of it, and whether it
// marks anything), whether it repeats, the bytes of the tail's element (one pointer: 8; 0: no
// tail); elem 0 for none.
static void check_shape(const char *form, void *h, uint32_t elem, uint64_t map, int is_array, uint32_t tail) {
  if (no_preload) elem = 0;
  const struct alaska_type_layout *l = alaska_typed_layout_of(alaska_translate(h));
  int ok = elem ? l && l->elem_bytes == elem && l->elem_map && l->elem_map[0] == map &&
                      l->elem_has_pointers == (map != 0) && l->is_array == is_array &&
                      l->tail_elem_bytes == tail && (!tail || l->tail_map[0] == 1)
                : !l;
  printf("[typed-sites] %s layout of %s", ok ? "PASS:" : "FAIL:", form);
  if (!ok && l)
    printf(": %u bytes, map %#llx, array %d, tail %u (want %u, %#llx, %d, %u)", l->elem_bytes,
        l->elem_map ? (unsigned long long)l->elem_map[0] : 0ull, l->is_array, l->tail_elem_bytes, elem,
        (unsigned long long)map, is_array, tail);
  else if (!ok)
    printf(": none (want %u bytes, map %#llx)", elem, (unsigned long long)map);
  printf("\n");
  if (!ok) failed = 1;
  if (l) alaska_typed_free_typed();
  else alaska_typed_free_untyped();
}
#else
static void check_shape(const char *form, void *h, uint32_t elem, uint64_t map, int is_array, uint32_t tail) {
  (void)form, (void)h, (void)elem, (void)map, (void)is_array, (void)tail;
}
#endif

// An array's, with no tail.
static void check_layout(const char *form, void *h, uint32_t elem, uint64_t map) {
  check_shape(form, h, elem, map, 1, 0);
}

static void *(*volatile alloc_fn)(size_t) = malloc;

__attribute__((noinline)) static void sites(int argc) {
  size_t len = 40 + (size_t)argc;
  struct node *obj = malloc(sizeof(struct node));
  // Bites only while this call's return address lands after obj's recorded site, in this function.
  void *ind = alloc_fn(len);
  char *buf = malloc(len);
  // Huge (no handle): its trailer is past the mapping's object.
  struct node *big = malloc(5000 * sizeof(struct node));
  check("typed site", obj, "node");
  check("site of a call through a pointer after a typed one", ind, "__uninterpreted_byte");
  check("byte buffer site", buf, "__uninterpreted_byte");
  check("huge typed site", big, "node");
  if (alaska_is_handle(big)) {
    printf("[typed-sites] FAIL: the huge object has a handle\n");
    failed = 1;
  }
  check_layout("typed site", obj, sizeof(struct node), 0x1);
  check_layout("site of a call through a pointer after a typed one", ind, 0, 0);
  check_layout("byte buffer site", buf, 0, 0);
  check_layout("huge typed site", big, sizeof(struct node), 0x1);
  free(big);
  free(buf);
  free(ind);
  free(obj);
}

__attribute__((noinline)) static void guesses(int argc) {
  size_t n = 2 + (size_t)argc;
  void *chars = malloc(n * sizeof(char));
  struct off *off = malloc(offsetof(struct off, data) + 48);
  struct flex *flex = malloc(sizeof(struct flex) + n * 8);
  struct hack *hack = malloc(sizeof(struct hack) + n * sizeof(struct node *));
  off->n = flex->n = hack->n = 0;  // so the types are in the program's metadata
  void *longs_first = malloc(n * sizeof(long) + n * sizeof(struct node *));
  void *nodes_first = malloc(n * sizeof(struct node *) + n * sizeof(long));
  void *grown = malloc(n * sizeof(struct node));
  void *grown_huge = malloc(n * sizeof(struct node));
  grown = realloc(grown, n * 32);
  grown_huge = realloc(grown_huge, n << 20);
  void *retyped = malloc(n * sizeof(struct node));
  retyped = realloc(retyped, n * sizeof(long));
  check_layout("char site", chars, 1, 0);
  check("offsetof site", off, "off");
  check_shape("offsetof site", off, sizeof(struct off), 0x1, 0, 0);
  check_shape("site of a flexible array", flex, sizeof(struct flex), 0x2, 0, 8);
  check_shape("site of a trailing array, sizes added", hack, offsetof(struct hack, tail), 0x2, 0, 8);
  check_layout("site of longs and pointers", longs_first, 0, 0);
  check_layout("site of pointers and longs", nodes_first, 0, 0);
  check("realloc from a site of no type", grown, "__uninterpreted_byte");
  check_layout("realloc from a site of no type", grown, 0, 0);
  check("huge realloc from a site of no type", grown_huge, "__uninterpreted_byte");
  check_layout("huge realloc from a site of no type", grown_huge, 0, 0);
  check_layout("realloc from a site of another type", retyped, sizeof(long), 0);
  free(retyped);
  free(grown_huge);
  free(grown);
  free(nodes_first);
  free(longs_first);
  free(hack);
  free(flex);
  free(off);
  free(chars);
}

// A type the typed free cannot lay out, an element over 16 MiB: untyped, and warned of.
struct blob {
  char b[17 << 20];
};

__attribute__((noinline)) static void unlaid(void) {
  struct blob *p = malloc(sizeof(struct blob));
  check("site of a type too big to lay out", p, "blob");
  check_layout("site of a type too big to lay out", p, 0, 0);
  free(p);
}

__attribute__((noinline)) static void untyped_lib(void) {
  void *p = ts_untyped_alloc(sizeof(struct node));
  check("site in a library allocscc never saw", p, NULL);
  check_layout("site in a library allocscc never saw", p, 0, 0);
  free(p);
}

#if ALASKA_REFCOUNT_FREE_TYPED
#include <dlfcn.h>
// A library unloaded, then a site's first allocation. libutil.so.1, a glibc stub, is one the
// program does not load.
__attribute__((noinline)) static void unload(void) {
  void *lib = dlopen("libutil.so.1", RTLD_NOW);
  if (lib == NULL || dlclose(lib) != 0) {
    printf("[typed-sites] FAIL: dlopen and dlclose libutil.so.1: %s\n", dlerror());
    failed = 1;
    return;
  }
  struct node *p = malloc(sizeof(struct node));
  check_layout("site after an unload", p, sizeof(struct node), 0x1);
  free(p);
}
#endif

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  no_preload = argc > 1 && strcmp(argv[1], "no-preload") == 0;
#if !ALASKA_REFCOUNT_FREE_TYPED
  printf("[typed-sites] ALASKA_REFCOUNT_FREE is not typed: skipping the layout checks.\n");
#endif
  sites(argc);
  guesses(argc);
  unlaid();
  untyped_lib();
#if ALASKA_REFCOUNT_FREE_TYPED
  unload();
#endif
  return failed;
}

#endif
