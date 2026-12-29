// A handle that an exchange or a compare-and-swap puts into a heap slot must be counted, and
// the one it replaces dropped: on success only, for a compare-and-swap. clang writes those of
// pointers as i64, and atomic stores too. Every form is checked for exact counts (see
// refcount_copy.h), then as one that replaces, one that fails, and on a global and a stack slot.
// Last, threads swap objects between shared slots and locals while the collector runs: no object
// is freed while it is in use, and all are at the end, each once.

#define TEST "refcount_exchange"
#include "refcount_copy.h"

#if !ALASKA_ENABLE_REFCOUNT

int main(void) {
  printf("[" TEST "] ALASKA_ENABLE_REFCOUNT is off; skipping.\n");
  return 0;
}

#else

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>

typedef _Atomic(void *) atomic_ptr;

#define FORM(name, stmt)                                                     \
  __attribute__((noinline)) static void name(void **dst, void **src, long n) { \
    for (long i = 0; i < n; i++) {                                           \
      void **d = &dst[i], *v = src[i];                                       \
      stmt;                                                                  \
    }                                                                        \
  }

FORM(atomic_store_n, __atomic_store_n(d, v, __ATOMIC_RELEASE))
FORM(xchg_n, __atomic_exchange_n(d, v, __ATOMIC_SEQ_CST))
FORM(xchg_c11, atomic_exchange((atomic_ptr *)d, v))
FORM(xchg_sync, __sync_lock_test_and_set(d, v))
FORM(cas_sync_bool, __sync_bool_compare_and_swap(d, NULL, v))
FORM(cas_sync_val, __sync_val_compare_and_swap(d, NULL, v))
FORM(cas_strong, void *e = NULL;
     __atomic_compare_exchange_n(d, &e, v, false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
FORM(cas_weak, void *e = NULL; while (!__atomic_compare_exchange_n(d, &e, v, true, __ATOMIC_ACQ_REL,
     __ATOMIC_RELAXED)) e = NULL)
FORM(cas_c11_strong, void *e = NULL; atomic_compare_exchange_strong((atomic_ptr *)d, &e, v))
FORM(cas_c11_weak, void *e = NULL;
     while (!atomic_compare_exchange_weak((atomic_ptr *)d, &e, v)) e = NULL)
// Between the two, the pointer is only ever an i64.
FORM(xchg_loaded, __atomic_exchange_n(d, __atomic_load_n(&src[i], __ATOMIC_ACQUIRE), __ATOMIC_SEQ_CST);
     (void)v)

static struct { const char *name; void (*copy)(void **, void **, long); } forms[] = {
  {"atomic store", atomic_store_n},
  {"exchange", xchg_n},
  {"c11 exchange", xchg_c11},
  {"__sync_lock_test_and_set", xchg_sync},
  {"__sync_bool_compare_and_swap", cas_sync_bool},
  {"__sync_val_compare_and_swap", cas_sync_val},
  {"strong compare-and-swap", cas_strong},
  {"weak compare-and-swap", cas_weak},
  {"c11 strong compare-and-swap", cas_c11_strong},
  {"c11 weak compare-and-swap", cas_c11_weak},
  {"exchange of an atomic load", xchg_loaded},
};
#define FORMS (int)(sizeof(forms) / sizeof(forms[0]))

static void **src, **dst;
static void *global_slot;

// dst holds the children, as src does: take them out again.
FORM(take_xchg, (void)v; __atomic_exchange_n(d, NULL, __ATOMIC_ACQ_REL))
FORM(take_cas, __sync_bool_compare_and_swap(d, v, NULL))
FORM(take_store, (void)v; __atomic_store_n(d, NULL, __ATOMIC_RELEASE))
// The slots are not null.
FORM(fail_cas_strong, void *e = NULL;
     __atomic_compare_exchange_n(d, &e, v, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
FORM(fail_cas_weak, void *e = NULL; atomic_compare_exchange_weak((atomic_ptr *)d, &e, v))
FORM(fail_cas_sync, __sync_val_compare_and_swap(d, NULL, v))
// Another child, then itself, in place of each.
FORM(replace, void *o = src[(i + 1) % n]; __atomic_exchange_n(d, o, __ATOMIC_SEQ_CST);
     __sync_bool_compare_and_swap(d, o, v); __sync_bool_compare_and_swap(d, v, v))

static void check_replacing(void) {
  make_children(src, N);
  xchg_n(dst, src, N);
  fail_cas_strong(dst, src, N);
  fail_cas_weak(dst, src, N);
  fail_cas_sync(dst, src, N);
  check_counts("failed compare-and-swaps", 2);
  replace(dst, src, N);
  check_counts("replacing exchanges", 2);
  take_xchg(dst, src, N);
  check_counts("exchange with null", 1);
  xchg_n(dst, src, N);
  take_cas(dst, src, N);
  check_counts("compare-and-swap to null", 1);
  xchg_n(dst, src, N);
  take_store(dst, src, N);
  check_counts("atomic store of null", 1);
}

__attribute__((noinline)) static void *swap_in(void **slot, void *v) {
  return __atomic_exchange_n(slot, v, __ATOMIC_SEQ_CST);
}

__attribute__((noinline)) static bool cas_in(void **slot, void *old, void *v) {
  return __sync_bool_compare_and_swap(slot, old, v);
}

// src holds the children, once each.
__attribute__((noinline)) static void check_slots(void) {
  __atomic_exchange_n(&global_slot, src[0], __ATOMIC_SEQ_CST);
  unsigned long in = alaska_get_refcount(src[0]);
  __sync_bool_compare_and_swap(&global_slot, src[0], NULL);
  unsigned long out = alaska_get_refcount(src[0]);
  if (in != 2 || out != 1) {
    fprintf(stderr, "[" TEST "] FAIL global slot: refcounts %lu, then %lu, want 2 and 1\n", in, out);
    failures++;
  }
  void *volatile seen = NULL, *local = NULL, *param = NULL;
  __atomic_exchange_n(&local, src[1], __ATOMIC_SEQ_CST);
  seen = local;
  swap_in(&param, src[1]);
  cas_in(&param, src[1], src[2]);
  cas_in(&param, src[1], src[3]);
  seen = param;
  (void)seen;
  check_counts("stack slots", 1);
}

#define THREADS 4
#define ROUNDS 300000
#define SHARED (N - THREADS)

static atomic_int running;

// Thread t swaps child SHARED + t, and then whatever it got, with the children in the shared
// slots; the one it has is in a local only.
static void *swapper(void *arg) {
  long t = (long)arg;
  void *mine = swap_in(&src[SHARED + t], NULL);
  unsigned r = (unsigned)t + 1;
  long bad = 0;
  for (int i = 0; i < ROUNDS; i++) {
    r = r * 1103515245u + 12345u;
    void **slot = &src[(r >> 16) % SHARED];
    if (i & 1) {
      mine = swap_in(slot, mine);
    } else {
      void *old = __atomic_load_n(slot, __ATOMIC_RELAXED);
      if (__atomic_compare_exchange_n(slot, &old, mine, i & 2, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
        mine = old;
    }
    bad += (*(long *)mine & ~0xffL) != MAGIC;
  }
  if (bad) {
    fprintf(stderr, "[" TEST "] FAIL thread %ld: read %ld freed objects\n", t, bad);
    __atomic_fetch_add(&failures, 1, __ATOMIC_SEQ_CST);
  }
  swap_in(&dst[t], mine);
  atomic_fetch_sub(&running, 1);
  return NULL;
}

// A slot freed twice is handed out twice.
__attribute__((noinline)) static void check_freed_once(void) {
  static uintptr_t got[4 * N];
  void **hold = (void **)hcalloc(4 * N, sizeof(void *));
  int twice = 0;
  for (int i = 0; i < 4 * N; i++) {
    hold[i] = halloc(2 * sizeof(long));
    got[i] = ~(uintptr_t)hold[i];
    for (int j = 0; j < i; j++) twice += got[j] == got[i];
  }
  if (twice) {
    fprintf(stderr, "[" TEST "] FAIL: %d objects were freed twice\n", twice);
    failures++;
  }
}

// In its own frame, which wait_reclaim() scrubs.
__attribute__((noinline)) static void check_all_there(void) {
  for (int i = 0; i < N; i++) {
    int at = 0;
    for (int k = 0; k < SHARED; k++) at += src[k] == CHILD(i);
    for (int k = 0; k < THREADS; k++) at += dst[k] == CHILD(i);
    if (at != 1 || !child_live(i)) {
      fprintf(stderr, "[" TEST "] FAIL swapping threads: child %d is in %d slots\n", i, at);
      failures++;
    }
  }
}

static void check_threads(void) {
  pthread_t th[THREADS];
  atomic_store(&running, THREADS);
  for (long t = 0; t < THREADS; t++) pthread_create(&th[t], NULL, swapper, (void *)t);
  while (atomic_load(&running)) {
#if ALASKA_ENABLE_CYCLE_COLLECTION
    alaska_collect_cycles();
#endif
    usleep(1000);
  }
  for (int t = 0; t < THREADS; t++) pthread_join(th[t], NULL);
  check_counts("swapping threads", 1);
  check_all_there();
  clear_slots(src, N);
  clear_slots(dst, N);
  check_reclaimed("swapping threads");
  check_freed_once();
}

int main(void) {
  src = (void **)hcalloc(N, sizeof(void *));
  dst = (void **)hcalloc(N, sizeof(void *));
  for (int f = 0; f < FORMS; f++) {
    make_children(src, N);
    check_counts(forms[f].name, 1);
    forms[f].copy(dst, src, N);
    check_counts(forms[f].name, 2);
    clear_slots(dst, N);
    clear_slots(src, N);
  }
  run_form("exchange", xchg_n, src, dst);
  run_form("compare-and-swap", cas_sync_bool, src, dst);
  if (failures) return finish();
  check_replacing();
  check_slots();
  check_threads();
  return finish();
}

#endif  // ALASKA_ENABLE_REFCOUNT
