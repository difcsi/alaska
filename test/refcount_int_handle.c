// A handle stored through an integer must be counted, since the runtime's conservative
// scans decrement it: built with alaska --refcount-int-stores, an integer store of a
// non-pointer type (uintptr_t is unsigned long) counts what it stores. Each child is held by one counted
// pointer slot of `A` and by a uintptr_t field of `B`; then `B` lets go of it:
//   free:      B is freed (dec-on-free of its fields)
//   overwrite: a pointer store of NULL over each field (its dec barrier)
//   memcpy:    zeros copied over the fields (the copy's dec scan)
//   mixed_lanes: a vectorised loop copies the handles, one word in four, the others
//              small integers, into B (one handle per vector store), then B is freed
// Each child's refcount is 2 after the integer store and 1 after the form, and the
// children, held only by A, survive. See refcount_copy.h for the checks.

#define TEST "refcount_int_handle"
#include "refcount_copy.h"
#include <string.h>

#if !ALASKA_ENABLE_REFCOUNT

int main(void) {
  printf("[" TEST "] ALASKA_ENABLE_REFCOUNT is off; skipping.\n");
  return 0;
}

#else

// The store under test: an integer store of the handle.
__attribute__((noinline)) static void int_store(uintptr_t *slot, uintptr_t v) { *slot = v; }

__attribute__((noinline)) static void int_fields(uintptr_t *f, int n) {
  for (int i = 0; i < n; i++) int_store(&f[i], (uintptr_t)CHILD(i));
}

static void drop_free(uintptr_t *f) { hfree(f); }

__attribute__((noinline)) static void ptr_store(uintptr_t *slot, void *v) { *(void **)slot = v; }

static void drop_overwrite(uintptr_t *f) {
  for (int i = 0; i < N; i++) ptr_store(&f[i], NULL);
}

static uintptr_t *zeros;

__attribute__((noinline)) static void copy(void *d, void *s, long n) { memcpy(d, s, n); }

static void drop_memcpy(uintptr_t *f) { copy(f, zeros, N * sizeof(uintptr_t)); }

static void fields(uintptr_t *f) { int_fields(f, N); }

// At -O3 the loop vectoriser makes its body a store of <4 x i64>.
__attribute__((noinline)) static void word_loop(uintptr_t *d, uintptr_t *s, long n) {
  for (long i = 0; i < n; i++) d[i] = s[i];
}

// The words come from the stack, which takes no barrier.
__attribute__((noinline)) static void mixed_lanes(uintptr_t *f) {
  uintptr_t w[4 * N];
  for (int i = 0; i < 4 * N; i++) w[i] = i % 4 ? (uintptr_t)i : (uintptr_t)CHILD(i / 4);
  word_loop(f, w, 4 * N);
}

// The plain driver's B is untyped: under the typed free a scan of B (its free, a copy over it)
// decrements nothing, and the checks after one are skipped.
#if ALASKA_REFCOUNT_FREE_TYPED
#define UNTYPED_DECS 0
#else
#define UNTYPED_DECS 1
#endif

static void **A;

// refcount_copy.h's run_form, for a form that stores the children into B and drops
// B's references, by a scan of B if `scans`.
static void run_drop_form(const char *what, void (*store)(uintptr_t *),
    void (*drop)(uintptr_t *), int scans) {
  int after = UNTYPED_DECS || !scans;
  uintptr_t *B = (uintptr_t *)hcalloc(4 * N, sizeof(uintptr_t));
  make_children(A, N);
  check_counts(what, 1);
  store(B);
  check_counts(what, 2);
  drop(B);
  wait_reclaim();  // a deferred free (and its dec scan) drains at a barrier
  if (after) check_counts(what, 1);
  check_survive(what, A);
  clear_slots(A, N);
  if (after)
    check_reclaimed(what);
  else
    printf("[" TEST " %s, after the drop] the typed free leaves untyped objects' children "
           "counted: skipping.\n", what);
}

int main(void) {
  A = (void **)hcalloc(N, sizeof(void *));
  zeros = (uintptr_t *)hcalloc(N, sizeof(uintptr_t));
  run_drop_form("free", fields, drop_free, 1);
  run_drop_form("overwrite", fields, drop_overwrite, 0);
  run_drop_form("memcpy", fields, drop_memcpy, 1);
  run_drop_form("mixed_lanes", mixed_lanes, drop_free, 1);
  return finish();
}

#endif  // ALASKA_ENABLE_REFCOUNT
