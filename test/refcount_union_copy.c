// A pointer in a union, copied through a local whose other member is read, which the optimiser
// used to split into stores of that member's type and the rest: uncounted.

#define TEST "refcount_union_copy"
#include "refcount_copy.h"
#include <string.h>

#if !ALASKA_ENABLE_REFCOUNT

int main(void) {
  printf("[" TEST "] ALASKA_ENABLE_REFCOUNT is off; skipping.\n");
  return 0;
}

#else

struct mixed { short a, b; int c; };
struct bits { unsigned a : 3, b : 29; unsigned c; };
struct wide { char tag; double d; void *q; };

static volatile long sink;
static void **src;
static void *volatile keep[2];

static void check(const char *what, const char *how, int got, int want) {
  if (got == want) return;
  fprintf(stderr, "[" TEST "] FAIL: %s, %s: %d, want %d\n", what, how, got, want);
  failures++;
}

// `other` is the member beside the pointer, `read` what is read of the local `v`, `next` the
// field after the union (it decides how the optimiser puts the pieces together again).
#define SHAPE(name, other, next, read)                                                     \
  typedef struct { union { void *p; other; } v; next; } T_##name;                          \
  __attribute__((noinline)) static void local_##name(T_##name *d, T_##name *s) {           \
    T_##name v = *s;                                                                       \
    if (v.tt == 3) sink = (long)(read);                                                    \
    *d = v;                                                                                \
  }                                                                                        \
  static inline void assign_##name(T_##name *d, const T_##name *s) { *d = *s; }            \
  __attribute__((noinline)) static void inlined_##name(T_##name *d, T_##name *s) {         \
    T_##name v;                                                                            \
    assign_##name(&v, s);                                                                  \
    if (v.tt == 3) sink = (long)(read);                                                    \
    assign_##name(d, &v);                                                                  \
  }                                                                                        \
  __attribute__((noinline)) static T_##name result_##name(T_##name v) {                    \
    if (v.tt == 3) sink = (long)(read);                                                    \
    return v;                                                                              \
  }                                                                                        \
  __attribute__((noinline)) static void passed_##name(T_##name *d, T_##name *s) {          \
    *d = result_##name(*s);                                                                \
  }                                                                                        \
  static void run_##name(void) {                                                           \
    void (*copy[])(T_##name *, T_##name *) = {local_##name, inlined_##name, passed_##name}; \
    const char *how[] = {"local", "inlined", "passed"};                                    \
    for (int c = 0; c < 3; c++) {                                                          \
      T_##name *s = hcalloc(N, sizeof *s), *d = hcalloc(N, sizeof *d);                     \
      keep[0] = s, keep[1] = d;                                                            \
      make_children(src, N);                                                               \
      for (int i = 0; i < N; i++) s[i].v.p = src[i], s[i].tt = 5;                          \
      clear_slots(src, N);                                                                 \
      for (int i = 0; i < N; i++) copy[c](&d[i], &s[i]);                                   \
      int counted = 0, same = 0;                                                           \
      for (int i = 0; i < N; i++) {                                                        \
        counted += alaska_get_refcount(CHILD(i)) == 2;                                     \
        same += d[i].v.p == CHILD(i) && d[i].tt == 5;                                      \
      }                                                                                    \
      check(#other, how[c], counted, N);                                                   \
      check(#other " (values)", how[c], same, N);                                          \
    }                                                                                      \
  }

SHAPE(ptr, char *q, int tt, (long)v.v.q)
SHAPE(lng, long n, int tt, v.v.n)
SHAPE(dbl, double n, int tt, v.v.n)
SHAPE(i32, int n, int tt, v.v.n)
SHAPE(i32x2, int n[2], char tt, v.v.n[0] + v.v.n[1])
SHAPE(flt, float n, char tt, v.v.n)
SHAPE(fltx2, float n[2], int tt, v.v.n[0] + v.v.n[1])
SHAPE(boolean, _Bool n, int tt, v.v.n)
SHAPE(chr8, char n[8], int tt, v.v.n[0] + v.v.n[5])
SHAPE(mixed, struct mixed n, int tt, v.v.n.a + v.v.n.c)
SHAPE(bits, struct bits n, char tt, v.v.n.a + v.v.n.c)
SHAPE(wide, struct wide n, int tt, v.v.n.tag + v.v.n.d)
SHAPE(nested, union { struct mixed m; double d; char c; } n, int tt, v.v.n.m.b + v.v.n.d + v.v.n.c)

// An array of unions.
typedef struct { union { void *p; double n; char c; } v[3]; int tt; } several;
__attribute__((noinline)) static void copy_several(several *d, several *s) {
  several v = *s;
  if (v.tt == 3) sink = v.v[1].n + v.v[2].c;
  *d = v;
}

// A small member written to a local, the rest left alone.
typedef struct { union { void *p; char c; double n; } v; int tt; } T;
__attribute__((noinline)) static void small(T *d, char c, int tt) {
  T v;
  v.v.c = c, v.tt = tt;
  if (tt == 3) sink = v.v.n;
  *d = v;
}

// *d = *s of a struct of one pointer.
struct box { void *p; };
__attribute__((noinline)) static void copy_box(struct box *d, struct box *s) { *d = *s; }

int main(void) {
  src = (void **)halloc(N * sizeof(void *));
  run_ptr(), run_lng(), run_dbl(), run_i32(), run_i32x2(), run_flt(), run_fltx2(), run_boolean();
  run_chr8(), run_mixed(), run_bits(), run_wide(), run_nested();

  several *s = hcalloc(N, sizeof *s), *d = hcalloc(N, sizeof *d);
  struct box *bs = hcalloc(N, sizeof *bs), *bd = hcalloc(N, sizeof *bd);
  keep[0] = s, keep[1] = d;
  make_children(src, N);
  for (int i = 0; i < N; i++) s[i].v[1].p = src[i], s[i].v[2].p = src[i], bs[i].p = src[i];
  clear_slots(src, N);
  for (int i = 0; i < N; i++) copy_several(&d[i], &s[i]), copy_box(&bd[i], &bs[i]);
  int counted = 0, same = 0;
  for (int i = 0; i < N; i++) {
    counted += alaska_get_refcount(CHILD(i)) == 6;
    same += d[i].v[1].p == CHILD(i) && d[i].v[2].p == CHILD(i) && bd[i].p == CHILD(i);
  }
  check("an array of unions and a struct of one pointer", "counts", counted, N);
  check("an array of unions and a struct of one pointer", "values", same, N);

  T t;
  small(&t, 'x', 7);
  check("a small member", "value", t.v.c == 'x' && t.tt == 7, 1);
  return finish();
}

#endif  // ALASKA_ENABLE_REFCOUNT
