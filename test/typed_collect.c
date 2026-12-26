// Integration test: under the typed free (ALASKA_REFCOUNT_FREE=typed) the cycle collector
// follows only the words an object's type marks as pointers; an untyped object has no edges.
// Built through allocscc (test/allocscc_test.sh) and run under the liballocs preload. Each check
// builds a cycle of struct s { long x; void *p; } joined by p (counted stores), drops it, and
// forces collections (alaska_collect_cycles, the stack scrubbed before each). The collector's
// decisions are read from the program's own counts, not from memory freed (under the preload
// the reclaim's hfree frees nothing): the members each collection freed, and refcounts:
//   typed_cycle:       two typed objects: both are freed;
//   untyped_cycle:     a typed object and one from a library allocscc never saw: neither is
//                      freed (the untyped one has no edges, so its count is never subtracted),
//                      and their counts are unchanged;
//   long_holds_handle: a typed cycle whose x holds the bits of a live handle outside it, held
//                      once by `keep`: the cycle is freed, that handle is not and its count is
//                      unchanged;
//   past_type:         so too with that long past an object's type, offsetof (struct off, data) + 48
//                      bytes, where a second struct off would have its p;
//   dead_object:       a typed object nobody asked the type of, dropped to a count of 0: the
//                      handle in its p loses the count.
// One PASS/FAIL line per check, naming it; exits non-zero on any FAIL.
//
// The same file builds the helper library (-DUNTYPED_LIB, the alaska driver alone).
#include <alaska.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#if defined(UNTYPED_LIB)

void *tc_untyped_alloc(size_t n) { return hcalloc(1, n); }

#elif !ALASKA_REFCOUNT_FREE_TYPED || !ALASKA_ENABLE_CYCLE_COLLECTION

int main(void) {
  printf("[typed-collect] ALASKA_REFCOUNT_FREE is not typed or cycle collection is off: skipping.\n");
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

#define TRIES 5
#define MASK 0x5a5a5a5a5a5a5a5aUL

static int failed;
static void **keep;            // the live handle, by a counted store
static uintptr_t g_a, g_b;     // the untyped cycle's members ^ MASK: no root holds them
static char why[256];

static void report(const char *form, int ok, const char *why) {
  printf("[typed-collect] %s %s%s%s\n", ok ? "PASS:" : "FAIL:", form, ok ? "" : ": ", ok ? "" : why);
  if (!ok) failed = 1;
}

__attribute__((noinline)) static void set_s(struct s *o, long x, void *p) {
  o->x = x;
  o->p = p;
}

// a <-> b by p, a's x = x, then dropped: each a candidate root (a decrement to non-zero).
__attribute__((noinline)) static void cycle(struct s *a, struct s *b, long x) {
  if (a == NULL || b == NULL) {
    printf("[typed-collect] FAIL: hcalloc\n");
    exit(1);
  }
  set_s(a, x, b);
  set_s(b, 0, a);
  alaska_inc_refcount(a);
  alaska_dec_refcount(a);
  alaska_inc_refcount(b);
  alaska_dec_refcount(b);
}

// Overwrite the stack below the caller and the scratch registers (see own_stack.c).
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

// Forced collections until `want` members are freed, at most TRIES; the members freed.
__attribute__((noinline)) static unsigned long collect(unsigned long want) {
  unsigned long n = 0;
  for (int i = 0; i < TRIES && n < want; i++) {
    scrub();
    n += alaska_collect_cycles();
  }
  return n;
}

__attribute__((noinline)) static void typed_cycle_build(void) {
  cycle(hcalloc(1, sizeof(struct s)), hcalloc(1, sizeof(struct s)), 0);
}

__attribute__((noinline)) static void typed_cycle(void) {
  typed_cycle_build();
  unsigned long n = collect(2);
  snprintf(why, sizeof why, "%lu members freed, want 2", n);
  report("typed_cycle", n == 2, why);
}

__attribute__((noinline)) static void untyped_cycle_build(void) {
  struct s *a = hcalloc(1, sizeof(struct s)), *b = tc_untyped_alloc(sizeof(struct s));
  cycle(a, b, 0);
  g_a = (uintptr_t)a ^ MASK;
  g_b = (uintptr_t)b ^ MASK;
}

__attribute__((noinline)) static void untyped_cycle(void) {
  untyped_cycle_build();
  unsigned long n = collect(1);
  unsigned long ca = alaska_get_refcount((void *)(g_a ^ MASK));
  unsigned long cb = alaska_get_refcount((void *)(g_b ^ MASK));
  snprintf(why, sizeof why, "%lu members freed, want 0; counts %lu, %lu, want 1, 1", n, ca, cb);
  report("untyped_cycle", n == 0 && ca == 1 && cb == 1, why);
}

__attribute__((noinline)) static void held_build(void) {
  long *h = halloc(2 * sizeof(long));
  if (h == NULL) {
    printf("[typed-collect] FAIL: halloc\n");
    exit(1);
  }
  keep[0] = h;
}

__attribute__((noinline)) static void long_cycle_build(void) {
  cycle(hcalloc(1, sizeof(struct s)), hcalloc(1, sizeof(struct s)), (long)keep[0]);
}

__attribute__((noinline)) static void long_holds_handle(void) {
  held_build();
  scrub();
  alaska_collect_cycles();
  unsigned long before = alaska_get_refcount(keep[0]);
  long_cycle_build();
  unsigned long n = collect(2);
  unsigned long now = alaska_get_refcount(keep[0]);
  snprintf(why, sizeof why, "%lu members freed, want 2; held handle's count %lu -> %lu", n, before, now);
  report("long_holds_handle", n == 2 && now == before && before != 0, why);
}

__attribute__((noinline)) static void set_long(volatile long *o, long x) { *o = x; }

__attribute__((noinline)) static void past_type_build(void) {
  struct off *a = halloc(offsetof(struct off, data) + 48);
  a->data[0] = 0;
  set_long((long *)(a + 1), 0);
  set_long((long *)(a + 1) + 1, (long)keep[0]);
  cycle((struct s *)a, hcalloc(1, sizeof(struct s)), 0);
}

__attribute__((noinline)) static void past_type(void) {
  unsigned long before = alaska_get_refcount(keep[0]);
  past_type_build();
  unsigned long n = collect(2);
  unsigned long now = alaska_get_refcount(keep[0]);
  snprintf(why, sizeof why, "%lu members freed, want 2; held handle's count %lu -> %lu", n, before, now);
  report("past_type", n == 2 && now == before && before != 0, why);
}

__attribute__((noinline)) static void dead_build(void) {
  struct s *a = hcalloc(1, sizeof(struct s));
  set_s(a, 0, keep[0]);
  alaska_inc_refcount(a);
  alaska_dec_refcount(a);
}

__attribute__((noinline)) static void dead_object(void) {
  unsigned long before = alaska_get_refcount(keep[0]);
  dead_build();
  unsigned long with = alaska_get_refcount(keep[0]), now = with;
  for (int i = 0; i < TRIES && now != before; i++) {
    scrub();
    alaska_collect_cycles();
    now = alaska_get_refcount(keep[0]);
  }
  snprintf(why, sizeof why, "the handle's count %lu -> %lu -> %lu, want back", before, with, now);
  report("dead_object", with == before + 1 && now == before, why);
}

int main(void) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  keep = hcalloc(1, sizeof(void *));
  typed_cycle();
  untyped_cycle();
  long_holds_handle();
  past_type();
  dead_object();
  return failed;
}

#endif
