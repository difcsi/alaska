// Integration test: under the typed free (ALASKA_REFCOUNT_FREE=typed) a byte copy decrements only
// the destination words its object's type marks as pointers; it still increments every handle it
// copies. Built through allocscc (test/allocscc_test.sh) and run under the liballocs preload. Each
// check memcpys a struct s { long x; void *p; } (a call with a run-time length, so it stays a
// copy) and compares counts before and after, each read after a forced collection. Children are
// also held by `keep`, so a decremented child is still live:
//   pointer_word: over a typed struct s whose p held child c: c drops by 1, the copied p rises;
//   long_word:    over a typed struct s whose x held a live handle's bits: that handle unchanged;
//   untyped:      into a struct s from a library allocscc never saw: the copied p rises, the old
//                 p's child is unchanged;
//   array_elems:  element 0 of a typed array of 2 over element 1: element 0's child rises by 1,
//                 element 1's drops by 1;
//   huge_array:   over element K of a typed array of 1M (a huge object) whose x held a live
//                 handle's bits and p child c: c drops by 1, the handle and element K + 1's child
//                 unchanged, the copied p rises by 1 (that the decrement costs the words copied,
//                 not the 16 MB object, is TypedLayout.WalkRange's: no timing here);
//   past_type:    over a struct s past the one an offsetof (struct off, data) + 48 bytes object
//                 is typed as, a long there holding a live handle where a second struct off would
//                 have its p: that handle unchanged, the copied p rises;
//   global:       over a global struct s whose p held child c: c unchanged, the copied p rises;
//   locality:     over a typed struct s localize_structure moved into a locality page, whose p
//                 held child c: c unchanged (the typed free cannot find such an object from an
//                 address in it), the copied p rises.
// One PASS/FAIL line per check, naming it; exits non-zero on any FAIL. The untyped, past_type,
// global and locality copies leak the handle they overwrite, each warned of once (typed-copy.cmake). If
// localize_structure does not move the object within 5 s, the locality check skips.
// Without anchorage there are no locality pages: that check is left out.
//
// The same file builds the helper library (-DUNTYPED_LIB, the alaska driver alone).
#include <alaska.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(UNTYPED_LIB)

void *tc_untyped_alloc(size_t n) { return hcalloc(1, n); }

#elif !ALASKA_REFCOUNT_FREE_TYPED

int main(void) {
  printf("[typed-copy] ALASKA_REFCOUNT_FREE is not typed: skipping.\n");
  return 0;
}

#else

struct s {
  long x;
  void *p;
};

struct off {
  long x;
  void *p;
  char data[16];
};

extern void *tc_untyped_alloc(size_t n);

#define KEEP 32
#define BIG (1 << 20)
#define K 1000

static int failed;
static void **keep;  // every child, by a counted store
static int kids;
static unsigned long before[KEEP];
static volatile size_t one = sizeof(struct s);

static void report(const char *form, int ok, const char *why) {
  printf("[typed-copy] %s %s%s%s\n", ok ? "PASS:" : "FAIL:", form, ok ? "" : ": ", ok ? "" : why);
  if (!ok) failed = 1;
}

// A new child, held by keep; its index.
__attribute__((noinline)) static int kid(void) {
  long *c = halloc(2 * sizeof(long));
  if (c == NULL || kids == KEEP) {
    printf("[typed-copy] FAIL: halloc\n");
    exit(1);
  }
  keep[kids] = c;
  return kids++;
}

__attribute__((noinline)) static void set_s(struct s *o, long x, void *p) {
  o->x = x;
  o->p = p;
}

__attribute__((noinline)) static void copy(struct s *d, struct s *src) { memcpy(d, src, one); }

// Children's counts now.
__attribute__((noinline)) static void counts(void) {
  alaska_collect_cycles();
  for (int i = 0; i < kids; i++) before[i] = alaska_get_refcount(keep[i]);
}

// Child i changed by `by` since counts(); says how it did not.
static char why[256];
__attribute__((noinline)) static int changed(int i, long by) {
  alaska_collect_cycles();
  unsigned long now = alaska_get_refcount(keep[i]);
  if ((long)(now - before[i]) == by) return 1;
  snprintf(why, sizeof why, "child %d: count %lu -> %lu (want %+ld)", i, before[i], now, by);
  return 0;
}

__attribute__((noinline)) static void pointer_word(void) {
  struct s *d = hcalloc(1, sizeof(struct s)), *src = hcalloc(1, sizeof(struct s));
  int c = kid(), q = kid();
  set_s(d, 0, keep[c]);
  set_s(src, 0, keep[q]);
  counts();
  copy(d, src);
  int ok = changed(c, -1);
  if (ok) ok = changed(q, 1);
  report("pointer_word", ok, why);
}

__attribute__((noinline)) static void long_word(void) {
  struct s *d = hcalloc(1, sizeof(struct s)), *src = hcalloc(1, sizeof(struct s));
  int b = kid(), q = kid();
  set_s(d, (long)keep[b], NULL);
  set_s(src, 0, keep[q]);
  counts();
  copy(d, src);
  int ok = changed(b, 0);
  if (ok) ok = changed(q, 1);
  report("long_word", ok, why);
}

__attribute__((noinline)) static void untyped(void) {
  struct s *d = tc_untyped_alloc(sizeof(struct s)), *src = hcalloc(1, sizeof(struct s));
  int c = kid(), q = kid();
  set_s(d, 0, keep[c]);
  set_s(src, 0, keep[q]);
  counts();
  copy(d, src);
  int ok = changed(c, 0);
  if (ok) ok = changed(q, 1);
  report("untyped", ok, why);
}

__attribute__((noinline)) static void array_elems(void) {
  struct s *arr = hcalloc(2, sizeof(struct s));
  int c0 = kid(), c1 = kid();
  set_s(&arr[0], 0, keep[c0]);
  set_s(&arr[1], 0, keep[c1]);
  counts();
  copy(&arr[1], &arr[0]);
  int ok = changed(c0, 1);
  if (ok) ok = changed(c1, -1);
  report("array_elems", ok, why);
}

__attribute__((noinline)) static void huge_array(void) {
  struct s *arr = hcalloc(BIG, sizeof(struct s)), *src = hcalloc(1, sizeof(struct s));
  if (arr == NULL || alaska_is_handle(arr)) {
    report("huge_array", 0, "the array is not huge");
    return;
  }
  int b = kid(), c = kid(), n = kid(), q = kid();
  set_s(&arr[K], (long)keep[b], keep[c]);
  set_s(&arr[K + 1], 0, keep[n]);
  set_s(src, 0, keep[q]);
  counts();
  copy(&arr[K], src);
  int ok = changed(c, -1);
  if (ok) ok = changed(b, 0);
  if (ok) ok = changed(n, 0);
  if (ok) ok = changed(q, 1);
  report("huge_array", ok, why);
}

__attribute__((noinline)) static void set_long(volatile long *o, long x) { *o = x; }

__attribute__((noinline)) static void past_type(void) {
  struct off *d = halloc(offsetof(struct off, data) + 48);
  struct s *src = hcalloc(1, sizeof(struct s));
  int b = kid(), q = kid();
  d->p = NULL;
  set_long((long *)(d + 1), 0);
  set_long((long *)(d + 1) + 1, (long)keep[b]);
  set_s(src, 0, keep[q]);
  counts();
  copy((struct s *)(d + 1), src);
  int ok = changed(b, 0);
  if (ok) ok = changed(q, 1);
  report("past_type", ok, why);
}

static struct s global_s;

__attribute__((noinline)) static void global(void) {
  struct s *src = hcalloc(1, sizeof(struct s));
  int c = kid(), q = kid();
  set_s(&global_s, 0, keep[c]);
  set_s(src, 0, keep[q]);
  counts();
  copy(&global_s, src);
  int ok = changed(c, 0);
  if (ok) ok = changed(q, 1);
  report("global", ok, why);
}

#if ALASKA_ENABLE_ANCHORAGE
// Takes the handle as an integer: a pointer argument to libalaska is translated at the call.
bool localize_structure(uint64_t ptr);

#define MASK 0x5a5a5a5a5a5a5a5aUL
static uintptr_t g_d;  // the destination ^ MASK: only `holder` holds it, so it is not pinned

// Overwrite the stack below the caller and the scratch registers (as typed_collect.c).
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

__attribute__((noinline)) static void locality_build(struct s *holder, int c) {
  struct s *d = hcalloc(1, sizeof(struct s));
  set_s(d, 0, keep[c]);
  set_s(holder, 0, d);
  g_d = (uintptr_t)d ^ MASK;
}

__attribute__((noinline)) static uintptr_t raw_d(void) {
  return (uintptr_t)alaska_translate((void *)(g_d ^ MASK));
}

__attribute__((noinline)) static void locality(void) {
  struct s *holder = hcalloc(1, sizeof(struct s)), *src = hcalloc(1, sizeof(struct s));
  int c = kid(), q = kid();
  locality_build(holder, c);
  set_s(src, 0, keep[q]);
  uintptr_t was = raw_d();
  // Its barrier is not forced: it runs only past the last one's minimum interval (250 ms),
  // which the periodic barrier keeps renewing. Polled, for up to 5 s; the move is only the
  // check's precondition, so on a machine too loaded for it the check skips, and so does
  // typed-copy.cmake's check of its warning.
  int moved = 0;
  for (int t = 0; t < 1000 && !moved; t++) {
    usleep(5 * 1000);
    scrub();
    moved = localize_structure((uint64_t)holder) && raw_d() != was;
  }
  if (!moved) {
    printf("[typed_copy locality] localize_structure did not move the object in time: skipping.\n");
    return;
  }
  counts();
  copy((struct s *)(g_d ^ MASK), src);
  int ok = changed(c, 0);
  if (ok) ok = changed(q, 1);
  report("locality", ok, why);
}
#endif

int main(void) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  keep = hcalloc(KEEP, sizeof(void *));
  pointer_word();
  long_word();
  untyped();
  array_elems();
  huge_array();
  past_type();
  global();
#if ALASKA_ENABLE_ANCHORAGE
  locality();
#endif
  return failed;
}

#endif
