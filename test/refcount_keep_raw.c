// A temporary malloc'd array of handles must take part in refcounting. Keep-raw
// leaves a malloc whose result does not escape its function on the libc allocator:
// the handles stored into it are counted, but libc's free runs no dec-on-free, and
// the first store into each slot decrements whatever stale word libc left there
// (often a handle from an earlier round, possibly live again). See refcount_copy.h
// for the checks; each form runs twice, so the second array can be the first's chunk.
// The same with the handles kept as uintptr_t (stores tagged "long"), where integer
// stores are counted: in ALASKA_REFCOUNT_STORE_DESIGN a, or built with
// --refcount-int-stores (and -DREFCOUNT_INT_STORES). Last, a region that stays raw
// takes no barriers: a null store into it decrements nothing, though libc hands it a
// chunk whose words name live children; and one passed to a callee that stores with a
// full barrier does not stay raw.

#define TEST "refcount_keep_raw"
#include "refcount_copy.h"

#if !ALASKA_ENABLE_REFCOUNT

int main(void) {
  printf("[" TEST "] ALASKA_ENABLE_REFCOUNT is off; skipping.\n");
  return 0;
}

#else

volatile long count = N;

#if ALASKA_REFCOUNT_STORE_DESIGN_A || REFCOUNT_INT_STORES
#define INT_ROUNDS 1
#else
#define INT_ROUNDS 0
#endif

// The plain driver's arrays are untyped: under the typed free their free decrements no child,
// and the checks after it are skipped.
#if ALASKA_REFCOUNT_FREE_TYPED
#define UNTYPED_DECS 0
#else
#define UNTYPED_DECS 1
#endif

// The children pass through a local array that does not escape: src -> tmp, src
// cleared, a reclaim with tmp as their only holder, tmp -> dst, tmp freed.
__attribute__((noinline)) static void via_tmp(void **dst, void **src) {
  long n = count;
  void **tmp = (void **)malloc(n * sizeof(void *));
  for (long i = 0; i < n; i++) tmp[i] = src[i];
  clear_slots(src, n);
  for (int k = 0; k < 3; k++) wait_reclaim();
  int lost = 0;
  for (long i = 0; i < n; i++) lost += !child_live(i);
  if (lost) {
    fprintf(stderr, "[" TEST "] FAIL: %d/%d children held by the array were freed\n", lost, N);
    failures++;
  }
  for (long i = 0; i < n; i++) dst[i] = tmp[i];
  free(tmp);
}

// The same through an array of uintptr_t.
__attribute__((noinline)) static void via_int(void **dst, void **src) {
  long n = count;
  uintptr_t *tmp = (uintptr_t *)malloc(n * sizeof(uintptr_t));
  for (long i = 0; i < n; i++) tmp[i] = (uintptr_t)src[i];
  clear_slots(src, n);
  for (int k = 0; k < 3; k++) wait_reclaim();
  int lost = 0;
  for (long i = 0; i < n; i++) lost += !child_live(i);
  if (lost) {
    fprintf(stderr, "[" TEST "] FAIL: %d/%d children held by the uintptr_t array were freed\n", lost, N);
    failures++;
  }
  for (long i = 0; i < n; i++) dst[i] = (void *)tmp[i];
  free(tmp);
}

extern void *__libc_malloc(size_t);
extern void __libc_free(void *);

// Leave each child's handle in a freed libc chunk, written byte by byte (no barrier).
__attribute__((noinline)) static void leave_handles(long n) {
  volatile unsigned char *b = (volatile unsigned char *)__libc_malloc(n * sizeof(void *));
  for (long i = 0; i < n; i++) {
    uintptr_t h = (uintptr_t)CHILD(i);
    for (int j = 0; j < 8; j++) b[i * 8 + j] = h >> (8 * j);
  }
  __libc_free((void *)b);
}

// Kept raw: only nulls are stored into it. Returns how many of its words held their
// child's handle first (libc reused leave_handles' chunk), or -1 if it read back wrong.
__attribute__((noinline)) static long clear_kept(long n) {
  void *volatile *tmp = (void *volatile *)malloc(n * sizeof(void *));
  long left = 0, bad = 0;
  for (long i = 0; i < n; i++) left += tmp[i] == CHILD(i);
  for (long i = 0; i < n; i++) tmp[i] = NULL;
  for (long i = 0; i < n; i++) bad += tmp[i] != NULL;
  free((void *)tmp);
  return bad ? -1 : left;
}

// Stores nulls into p[0..n), with a full barrier: no region passed here stays raw.
__attribute__((noinline)) static void nullify(void *volatile *p, long n) {
  for (long i = 0; i < n; i++) p[i] = NULL;
}

// As clear_kept, through nullify. Returns the words that read back wrong.
__attribute__((noinline)) static long clear_via(long n) {
  void *volatile *tmp = (void *volatile *)malloc(n * sizeof(void *));
  nullify(tmp, n);
  long bad = 0;
  for (long i = 0; i < n; i++) bad += tmp[i] != NULL;
  free((void *)tmp);
  return bad;
}

static void **src, **dst;

int main(void) {
  src = (void **)halloc(N * sizeof(void *));
  dst = (void **)halloc(N * sizeof(void *));
  for (int round = 0; round < 4; round++) {
    int ints = round & 1;
    if (ints && !INT_ROUNDS) continue;
    const char *what = ints ? "after the uintptr_t array" : "after the array";
    make_children(src, N);
    check_counts("made", 1);
    (ints ? via_int : via_tmp)(dst, src);
    wait_reclaim();  // drains the deferred free, and its dec-on-free
    if (UNTYPED_DECS) check_counts(what, 1);
    check_survive(what, dst);
    clear_slots(dst, N);
    if (UNTYPED_DECS)
      check_reclaimed(what);
    else
      printf("[" TEST " %s] the typed free leaves untyped objects' children counted: "
             "skipping.\n", what);
  }
  make_children(src, N);
  leave_handles(N);
  long left = clear_kept(count);
  if (left <= 0) {
    fprintf(stderr, "[" TEST "] FAIL: %s\n",
        left ? "the kept region read back wrong"
             : "libc did not reuse the chunk; the kept region was not tested");
    failures++;
  }
  check_counts("after the kept region", 1);
  check_survive("after the kept region", src);
  clear_slots(src, N);
  check_reclaimed("after the kept region");
  make_children(src, N);
  leave_handles(N);
  if (clear_via(count)) {
    fprintf(stderr, "[" TEST "] FAIL: the region cleared by a callee read back wrong\n");
    failures++;
  }
  check_counts("after the callee", 1);
  check_survive("after the callee", src);
  clear_slots(src, N);
  check_reclaimed("after the callee");
  return finish();
}

#endif  // ALASKA_ENABLE_REFCOUNT
