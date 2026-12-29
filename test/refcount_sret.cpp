// C++17 builds `new V(make())` (and a member initialized with make()) in place: make() gets
// the heap object as its sret slot. make() does not count its stores there (the slot may be
// a stack temporary); the caller must count what it left in a heap slot, or the handles are
// held with no count and freed once their other references go. Each child is held by a
// global slot, put into a V by one form, then the slot is cleared: the V alone must keep it
// (count 1) across reclaim periods, and it must be reclaimed once the V's reference goes
// (counted no more than once). A V on the stack takes no count. Self-checks.

#include <alaska.h>
#include <new>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#if !ALASKA_ENABLE_REFCOUNT
int main() {
  printf("[refcount_sret] ALASKA_ENABLE_REFCOUNT is off; skipping.\n");
  return 0;
}
#else

#define N 32
#define MAGIC 0x5eed000000000000L

struct V {
  void *a;
  long tag;
  long pad[2];  // over 16 bytes: returned through sret
};

struct W {
  long x;
  V v;
  W(void *p, long i);
};

// Children are kept complemented, so no stack or global scan takes them for roots.
static uintptr_t hidden[N];
static void *slots[N];
static V *vs[N];
static int failures;
static volatile long g_throw = -1;

#define CHILD(i) ((void *)~hidden[i])

__attribute__((noinline)) V make(void *p, long i) {
  V v;
  v.a = p;
  v.tag = i;
  v.pad[0] = v.pad[1] = 0;
  return v;
}

// Passes its own sret slot on: counted once, by its caller.
__attribute__((noinline)) V make_fwd(void *p, long i) { return make(p, i); }

// May throw: `new V(make_throw())` is an invoke.
__attribute__((noinline)) V make_throw(void *p, long i) {
  if (i == g_throw) throw i;
  return make(p, i);
}

__attribute__((noinline)) W::W(void *p, long i) : x(i), v(make(p, i)) {}

__attribute__((noinline)) static void scrub_stack() {
  volatile uintptr_t buf[2048];
  for (int i = 0; i < 2048; i++) buf[i] = (uintptr_t)i;
}

__attribute__((noinline)) static void wait_reclaim() {
  scrub_stack();
  usleep(300 * 1000);
}

__attribute__((noinline)) static void new_children() {
  for (int i = 0; i < N; i++) {
    long *c = (long *)malloc(2 * sizeof(long));
    c[0] = MAGIC | i;
    slots[i] = c;
    hidden[i] = ~(uintptr_t)c;
  }
}

__attribute__((noinline)) static int child_live(int i) {
  if (alaska_usable_size(CHILD(i)) == 0) return 0;
  return ((long *)CHILD(i))[0] == (MAGIC | i);
}

__attribute__((noinline)) static void check_counts(const char *what, unsigned long want) {
  int bad = 0;
  for (int i = 0; i < N; i++) {
    unsigned long rc = alaska_get_refcount(CHILD(i));
    if (rc != want && bad++ < 3)
      fprintf(stderr, "[refcount_sret] %s: child %d refcount %lu, want %lu\n", what, i, rc, want);
  }
  if (bad) {
    fprintf(stderr, "[refcount_sret] FAIL %s: %d/%d children miscounted\n", what, bad, N);
    failures++;
  }
}

__attribute__((noinline)) static void build(int form) {
  for (int i = 0; i < N; i++) {
    switch (form) {
      case 0: vs[i] = new V(make(slots[i], i)); break;
      case 1: vs[i] = new (malloc(sizeof(V))) V(make(slots[i], i)); break;
      case 2: vs[i] = &(new (malloc(sizeof(W))) W(slots[i], i))->v; break;
      case 3: vs[i] = new V(make_fwd(slots[i], i)); break;
      default: vs[i] = new V(make_throw(slots[i], i)); break;
    }
  }
}

__attribute__((noinline)) static void sink(V *v) { __asm__ volatile("" : : "r"(v) : "memory"); }

__attribute__((noinline)) static void on_stack() {
  for (int i = 0; i < N; i++) {
    V v = make(slots[i], i);
    sink(&v);
  }
}

// Apart, so that run_form's registers hold none of them.
__attribute__((noinline)) static void drop() {
  for (int i = 0; i < N; i++) *(void *volatile *)&vs[i]->a = NULL;
}

__attribute__((noinline)) static void run_form(const char *what, int form) {
  new_children();
  check_counts(what, 1);
  build(form);
  check_counts(what, 2);
  for (int i = 0; i < N; i++) *(void *volatile *)&slots[i] = NULL;
  check_counts(what, 1);
  for (int k = 0; k < 3; k++) wait_reclaim();
  int lost = 0;
  for (int i = 0; i < N; i++)
    if (!child_live(i) || vs[i]->a != CHILD(i)) lost++;
  if (lost) {
    fprintf(stderr, "[refcount_sret] FAIL %s: %d/%d children held by a V were freed\n", what, lost, N);
    failures++;
    return;
  }
  drop();
  int live = N;
  for (int k = 0; k < 10 && live > 0; k++) {
    wait_reclaim();
    live = 0;
    for (int i = 0; i < N; i++) live += child_live(i);
  }
  if (live) {
    fprintf(stderr, "[refcount_sret] FAIL %s: %d/%d unreferenced children were not reclaimed\n", what,
        live, N);
    failures++;
  }
}

int main() {
  run_form("new V(make())", 0);
  run_form("placement new V(make())", 1);
  run_form("member initialized with make()", 2);
  run_form("new V(make_fwd())", 3);
  run_form("new V(make_throw())", 4);

  new_children();
  on_stack();
  check_counts("V on the stack", 1);

  if (failures) {
    fprintf(stderr, "[refcount_sret] FAIL: %d check(s) failed\n", failures);
    return 1;
  }
  printf("[refcount_sret] PASS\n");
  return 0;
}

#endif
