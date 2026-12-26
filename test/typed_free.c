// Integration test: under the typed free (ALASKA_REFCOUNT_FREE=typed) a free decrements only
// the words its object's type marks as pointers. Built through allocscc (test/allocscc_test.sh)
// and run under the liballocs preload. Each check frees a parent with alaska_hfree_now (hfree
// leaves an object still counted to the collector) and compares its
// children's counts before and after, each read after a forced collection (it drains the
// deferred frees and applies their decrements). Children are also held by `keep`, so a
// decremented child is still live:
//   long_holds_handle: struct s { long x; void *p; }, x holding a live handle's bits: that
//                      object's count is unchanged, p's child's drops;
//   array_repeats:     3 of struct s: every element's child drops;
//   char_tail:         sizeof (struct s) + 21 bytes, a handle memcpy'd into the tail: the
//                      first element alone is walked, the tail's handle is not decremented;
//   huge:              5000 of struct s, a huge object (no handle): every child drops;
//   realloc_grow:      2 of struct s grown by hrealloc to 6000 (huge): every child drops;
//   realloc_shrink:    4 of struct s, each x holding a handle, shrunk by hrealloc to 2: only the p
//                      children of the 2 cut off drop;
//   compacted:         a struct s compaction moved: its child drops;
//   offsetof_once:     offsetof (struct off, data) + 48 bytes, twice struct off's size: the one
//                      struct off is walked, a long past it holding a handle is not decremented;
//   flexible:          a struct flex and 3 of its flexible array: every child drops;
//   sizes_added:       n * sizeof (long) + n * sizeof (struct s *), the longs holding handles, in
//                      no known order: neither they nor the children drop;
//   hack_added:        sizeof (struct hack) + 2 * sizeof (struct s *), which its trailing array
//                      goes on into: every child drops;
//   flexible_added:    so too a struct flex and 3 * sizeof (struct s *);
//   sizeof_plus:       sizeof (struct hdr) + 16, twice struct hdr's size: the one struct hdr is
//                      walked, a long past it holding a handle is not decremented;
//   char_data:         so too with struct one, whose own char data goes on into the rest;
//   either_size:       a struct s or a struct r, of a size variable that is either's: neither their
//                      longs holding handles nor their children drop;
//   size_reused:       a struct s, then a struct r, both of one size variable: each by its own type;
//   no_sizeof:         a struct s of a size that names no type: its child does not drop;
//   realloc_no_sizeof: 2 of struct s grown by such a realloc to 4, whose type it then has:
//                      none drops;
//   untyped:           a struct s from a library allocscc never saw: its child does not drop
//                      (the target checks the one-time warning).
// One PASS/FAIL line per check, naming it; exits non-zero on any FAIL.
//
// The same file builds the helper library (-DUNTYPED_LIB, the alaska driver alone).
#include <alaska.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(UNTYPED_LIB)

void *tf_untyped_alloc(size_t n) { return hcalloc(1, n); }

#elif !ALASKA_REFCOUNT_FREE_TYPED

int main(void) {
  printf("[typed-free] ALASKA_REFCOUNT_FREE is not typed: skipping.\n");
  return 0;
}

#else

struct s {
  long x;
  void *p;
};

struct off {
  void *p;
  long n;
  char data[16];
};

struct flex {
  long x;
  struct s *tail[];
};

struct hdr {
  struct hdr *next;
  long n;
};

struct one {
  void *next;
  char data[8];
};

struct r {
  void *p;
  long x;
};

struct hack {
  long x;
  struct s *tail[1];
};

extern void *tf_untyped_alloc(size_t n);

#define HUGE 5000
#define GROWN 6000
#define KEEP (2 + 3 + 2 + HUGE + GROWN + 2 + 2 + 3 + 4 + 3 + 1 + 4 + 8 + 3 + 2 + 2 + 4 + 4)
#define FILLERS 256

static int failed;
static void **keep;  // every child, by a counted store
static int kids;
static unsigned long before[KEEP];

static void report(const char *form, int ok, const char *why) {
  printf("[typed-free] %s %s%s%s\n", ok ? "PASS:" : "FAIL:", form, ok ? "" : ": ", ok ? "" : why);
  if (!ok) failed = 1;
}

// A new child, held by keep; its index.
__attribute__((noinline)) static int kid(void) {
  long *c = halloc(2 * sizeof(long));
  if (c == NULL) {
    printf("[typed-free] FAIL: halloc\n");
    exit(1);
  }
  keep[kids] = c;
  return kids++;
}

__attribute__((noinline)) static void set_s(struct s *o, long x, void *p) {
  o->x = x;
  o->p = p;
}

// Children [from, from + n): their counts now.
__attribute__((noinline)) static void counts(int from, int n) {
  alaska_collect_cycles();
  for (int i = from; i < from + n; i++) before[i] = alaska_get_refcount(keep[i]);
}

// Children [from, from + n) each dropped `drop` since counts(); says the first that did not.
static char why[256];
__attribute__((noinline)) static int dropped(int from, int n, unsigned long drop) {
  alaska_collect_cycles();
  int bad = 0;
  for (int i = from; i < from + n; i++) {
    unsigned long now = alaska_get_refcount(keep[i]);
    if (now + drop == before[i]) continue;
    if (!bad)
      snprintf(why, sizeof why, "child %d of %d: count %lu -> %lu (want -%lu)", i - from, n, before[i], now, drop);
    bad++;
  }
  return !bad;
}

__attribute__((noinline)) static void long_holds_handle(void) {
  struct s *a = hcalloc(1, sizeof(struct s));
  int b = kid(), c = kid();
  set_s(a, (long)keep[b], keep[c]);
  counts(b, 2);
  alaska_hfree_now(a);
  int ok = dropped(b, 1, 0);
  if (ok) ok = dropped(c, 1, 1);
  report("long_holds_handle", ok, why);
}

__attribute__((noinline)) static void array_repeats(void) {
  struct s *arr = hcalloc(3, sizeof(struct s));
  int k = kids;
  for (int i = 0; i < 3; i++) set_s(&arr[i], 0, keep[kid()]);
  counts(k, 3);
  alaska_hfree_now(arr);
  report("array_repeats", dropped(k, 3, 1), why);
}

__attribute__((noinline)) static void put_tail(struct s *t, long l) { memcpy((char *)(t + 1), &l, sizeof l); }

__attribute__((noinline)) static void char_tail(void) {
  struct s *t = hcalloc(1, sizeof(struct s) + 21);
  int p = kid(), d = kid();
  set_s(t, 0, keep[p]);
  put_tail(t, (long)keep[d]);
  counts(p, 2);
  alaska_hfree_now(t);
  int ok = dropped(p, 1, 1);
  if (ok) ok = dropped(d, 1, 0);
  report("char_tail", ok, why);
}

__attribute__((noinline)) static void huge(void) {
  struct s *h = hcalloc(HUGE, sizeof(struct s));
  if (alaska_is_handle(h)) {
    report("huge", 0, "the array has a handle, it is not huge");
    return;
  }
  int k = kids;
  for (int i = 0; i < HUGE; i++) set_s(&h[i], 0, keep[kid()]);
  counts(k, HUGE);
  alaska_hfree_now(h);
  report("huge", dropped(k, HUGE, 1), why);
}

__attribute__((noinline)) static void realloc_grow(void) {
  struct s *r = hcalloc(2, sizeof(struct s));
  int k = kids;
  for (int i = 0; i < 2; i++) set_s(&r[i], 0, keep[kid()]);
  r = hrealloc(r, GROWN * sizeof(struct s));
  if (r == NULL || alaska_is_handle(r)) {
    report("realloc_grow", 0, "the grown array is not huge");
    return;
  }
  for (int i = 2; i < GROWN; i++) set_s(&r[i], 0, keep[kid()]);
  counts(k, GROWN);
  alaska_hfree_now(r);
  report("realloc_grow", dropped(k, GROWN, 1), why);
}

__attribute__((noinline)) static void realloc_shrink(void) {
  struct s *r = hcalloc(4, sizeof(struct s));
  int k = kids;
  for (int i = 0; i < 8; i++) kid();
  for (int i = 0; i < 4; i++) set_s(&r[i], (long)keep[k + 4 + i], keep[k + i]);
  counts(k, 8);
  r = hrealloc(r, 2 * sizeof(struct s));
  int ok = dropped(k, 2, 0);
  if (ok) ok = dropped(k + 2, 2, 1);
  if (ok) ok = dropped(k + 4, 4, 0);
  report("realloc_shrink", ok, why);
  alaska_hfree_now(r);
}

// As liballocs_queries.c: compaction moves an object down over freed slots below it. `moved`
// is in a global, which keeps it alive without pinning it, as a stack would.
static struct s *moved;
static struct s *fillers[FILLERS];
static uintptr_t moved_from;
static int moved_kid;

__attribute__((noinline)) static void scrub(void) {
  volatile uintptr_t buf[2048];
  for (int i = 0; i < 2048; i++) buf[i] = (uintptr_t)i;
#if defined(__x86_64__)
  __asm__ volatile("xor %%eax, %%eax; xor %%ecx, %%ecx; xor %%edx, %%edx; xor %%esi, %%esi;"
                   "xor %%edi, %%edi; xor %%r8d, %%r8d; xor %%r9d, %%r9d; xor %%r10d, %%r10d;"
                   "xor %%r11d, %%r11d"
                   ::: "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "memory");
#endif
}

__attribute__((noinline)) static void moved_setup(void) {
  for (int i = 0; i < FILLERS; i++) fillers[i] = hcalloc(1, sizeof(struct s));
  moved = hcalloc(1, sizeof(struct s));
  moved_kid = kid();
  set_s(moved, 0, keep[moved_kid]);
  moved_from = (uintptr_t)alaska_translate(moved);
  for (int i = 0; i < FILLERS; i++) {
    alaska_hfree_now(fillers[i]);
    fillers[i] = NULL;
  }
}

__attribute__((noinline)) static int moved_yet(void) { return (uintptr_t)alaska_translate(moved) != moved_from; }

__attribute__((noinline)) static void compacted(void) {
  moved_setup();
  scrub();
  unsigned long t0 = alaska_timestamp() / 1000000UL;
  while (!moved_yet() && alaska_timestamp() / 1000000UL - t0 < 10000) usleep(20 * 1000);
  if (!moved_yet()) {
    report("compacted", 0, "not moved by compaction within 10 s");
    return;
  }
  counts(moved_kid, 1);
  alaska_hfree_now(moved);
  moved = NULL;
  report("compacted", dropped(moved_kid, 1, 1), why);
}

__attribute__((noinline)) static void set_long(volatile long *o, long x) { *o = x; }
__attribute__((noinline)) static void set_ptr(struct s **o, void *p) { *o = p; }

__attribute__((noinline)) static void offsetof_once(void) {
  struct off *o = halloc(offsetof(struct off, data) + 48);
  int p = kid(), d = kid();
  o->p = keep[p];
  o->n = 0;
  set_long((long *)(o + 1), (long)keep[d]);
  counts(p, 2);
  alaska_hfree_now(o);
  int ok = dropped(p, 1, 1);
  if (ok) ok = dropped(d, 1, 0);
  report("offsetof_once", ok, why);
}

__attribute__((noinline)) static void flexible(void) {
  struct flex *f = halloc(sizeof(struct flex) + 3 * 8);
  int k = kids;
  f->x = 0;
  for (int i = 0; i < 3; i++) set_ptr(&f->tail[i], keep[kid()]);
  counts(k, 3);
  alaska_hfree_now(f);
  report("flexible", dropped(k, 3, 1), why);
}

__attribute__((noinline)) static void sizes_added(size_t n) {
  long *o = halloc(n * sizeof(long) + n * sizeof(struct s *));
  int k = kids;
  for (size_t i = 0; i < n; i++) set_long(&o[i], (long)keep[kid()]);
  for (size_t i = 0; i < n; i++) set_ptr((struct s **)&o[n + i], keep[kid()]);
  counts(k, 2 * n);
  alaska_hfree_now(o);
  report("sizes_added", dropped(k, 2 * n, 0), why);
}

__attribute__((noinline)) static void hack_added(size_t n) {
  struct hack *h = halloc(sizeof(struct hack) + n * sizeof(struct s *));
  int k = kids;
  h->x = 0;
  for (size_t i = 0; i < n + 1; i++) set_ptr(&h->tail[i], keep[kid()]);
  counts(k, n + 1);
  alaska_hfree_now(h);
  report("hack_added", dropped(k, n + 1, 1), why);
}

__attribute__((noinline)) static void flexible_added(size_t n) {
  struct flex *f = halloc(sizeof(struct flex) + n * sizeof(struct s *));
  int k = kids;
  f->x = 0;
  for (size_t i = 0; i < n; i++) set_ptr(&f->tail[i], keep[kid()]);
  counts(k, n);
  alaska_hfree_now(f);
  report("flexible_added", dropped(k, n, 1), why);
}

// Child 0 in o's first word drops, child 1 in a long at o's word 2 does not.
__attribute__((noinline)) static void one_and_rest(const char *form, void *o, struct s **next) {
  int p = kid(), d = kid();
  set_ptr(next, keep[p]);
  set_long((long *)o + 2, (long)keep[d]);
  counts(p, 2);
  alaska_hfree_now(o);
  int ok = dropped(p, 1, 1);
  if (ok) ok = dropped(d, 1, 0);
  report(form, ok, why);
}

__attribute__((noinline)) static void sizeof_plus(void) {
  struct hdr *h = halloc(sizeof(struct hdr) + 16);
  h->n = 0;
  one_and_rest("sizeof_plus", h, (struct s **)&h->next);
}

__attribute__((noinline)) static void char_data(void) {
  struct one *o = halloc(sizeof(struct one) + 16);
  o->data[0] = 0;
  one_and_rest("char_data", o, (struct s **)&o->next);
}

// Children k: s's long, k + 1: its pointer, k + 2: r's pointer, k + 3: its long.
__attribute__((noinline)) static int s_and_r(struct s *s, struct r *r) {
  int k = kids;
  for (int i = 0; i < 4; i++) kid();
  set_s(s, (long)keep[k], keep[k + 1]);
  set_ptr((struct s **)&r->p, keep[k + 2]);
  set_long(&r->x, (long)keep[k + 3]);
  counts(k, 4);
  alaska_hfree_now(s);
  alaska_hfree_now(r);
  return k;
}

__attribute__((noinline)) static void *s_or_r(int which) {
  size_t size;
  if (which)
    size = sizeof(struct s);
  else
    size = sizeof(struct r);
  return halloc(size);
}

__attribute__((noinline)) static void either_size(void) {
  int k = s_and_r(s_or_r(1), s_or_r(0));
  report("either_size", dropped(k, 4, 0), why);
}

__attribute__((noinline)) static void size_reused(size_t n) {
  size_t size = n * sizeof(struct s);
  struct s *s = halloc(size);
  size = n * sizeof(struct r);
  struct r *r = halloc(size);
  int k = s_and_r(s, r);
  int ok = dropped(k, 1, 0);
  if (ok) ok = dropped(k + 1, 2, 1);
  if (ok) ok = dropped(k + 3, 1, 0);
  report("size_reused", ok, why);
}

__attribute__((noinline)) static void no_sizeof(size_t bytes) {
  struct s *o = halloc(bytes);
  int c = kid();
  set_s(o, 0, keep[c]);
  counts(c, 1);
  alaska_hfree_now(o);
  report("no_sizeof", dropped(c, 1, 0), why);
}

__attribute__((noinline)) static void realloc_no_sizeof(size_t bytes) {
  struct s *r = hcalloc(2, sizeof(struct s));
  int k = kids;
  r = hrealloc(r, bytes);
  for (int i = 0; i < 4; i++) set_s(&r[i], 0, keep[kid()]);
  counts(k, 4);
  alaska_hfree_now(r);
  report("realloc_no_sizeof", dropped(k, 4, 0), why);
}

__attribute__((noinline)) static void untyped(void) {
  struct s *u = tf_untyped_alloc(sizeof(struct s));
  int c = kid();
  set_s(u, 0, keep[c]);
  counts(c, 1);
  alaska_hfree_now(u);
  report("untyped", dropped(c, 1, 0), why);
}

int main(void) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  keep = hcalloc(KEEP, sizeof(void *));
  long_holds_handle();
  array_repeats();
  char_tail();
  huge();
  realloc_grow();
  realloc_shrink();
  compacted();
  offsetof_once();
  flexible();
  sizes_added(2);
  hack_added(2);
  flexible_added(3);
  sizeof_plus();
  char_data();
  either_size();
  size_reused(1);
  no_sizeof(16);
  realloc_no_sizeof(64);
  untyped();
  return failed;
}

#endif
