// Integration test: the refcount scan after a byte copy (alaska_inc_handles_in_range) incs every
// handle a memcpy put in its destination while barriers run and compaction moves objects.
//
// Each destination sits above freed slots, so compaction would move it; the scan holds the
// destination's handle (passed by the compiler) so it stays in place while the scan reads it.
// Every child's count must go up by exactly one per copy, and the copies must match.
// A destination moving afterwards shows compaction ran. (The old code kept the destination in
// place too, so this guards the scan; copy_inc_handle.sh checks the compiler passes the handle.)
#include <alaska.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !ALASKA_ENABLE_REFCOUNT

int main(void) {
  printf("[copy_inc_handle] ALASKA_ENABLE_REFCOUNT is off; skipping.\n");
  return 0;
}

#else

#include <unistd.h>

#define NCHILD 512
#define SZ (NCHILD * sizeof(void *))
#define FILLERS 4
#define MAXCOPIES 12000
#define RUN_MS 1500

static void **g_src;
static void **g_dest[MAXCOPIES];
static uintptr_t g_raw[MAXCOPIES];
static unsigned long g_rc0[NCHILD];

static unsigned long now_ms(void) { return alaska_timestamp() / 1000000UL; }

__attribute__((noinline)) static void copy_into(void **d, void **s) { memcpy(d, s, SZ); }

__attribute__((noinline)) static void **one_copy(int i) {
  void *f[FILLERS];
  for (int j = 0; j < FILLERS; j++) f[j] = malloc(SZ);
  void **d = malloc(SZ);
  for (int j = 0; j < FILLERS; j++) free(f[j]);
  copy_into(d, g_src);
  g_raw[i] = (uintptr_t)alaska_translate(d);
  return d;
}

int main(void) {
  g_src = malloc(SZ);
  for (int i = 0; i < NCHILD; i++) {
    g_src[i] = malloc(16);
    *(long *)g_src[i] = i;
  }
  alaska_barrier();  // apply any deferred incs
  for (int i = 0; i < NCHILD; i++) g_rc0[i] = alaska_get_refcount(g_src[i]);

  int n = 0;
  unsigned long t0 = now_ms();
  while (n < MAXCOPIES && now_ms() - t0 < RUN_MS) {
    g_dest[n] = one_copy(n);
    n++;
  }
  unsigned long ms = now_ms() - t0;
  alaska_barrier();  // apply any deferred incs

  for (int i = 0; i < NCHILD; i++) {
    unsigned long rc = alaska_get_refcount(g_src[i]);
    if (rc != g_rc0[i] + n) {
      printf("[copy_inc_handle] FAIL: child %d has refcount %lu, want %lu\n", i, rc, g_rc0[i] + n);
      return 1;
    }
  }
  for (int i = 0; i < n; i++) {
    if (memcmp(g_dest[i], g_src, SZ) != 0) {
      printf("[copy_inc_handle] FAIL: copy %d differs from its source\n", i);
      return 1;
    }
  }

#if ALASKA_ENABLE_ANCHORAGE
  int moved = 0;
  t0 = now_ms();
  while (!moved && now_ms() - t0 < 10000) {
    for (int i = 0; i < n && !moved; i++)
      if ((uintptr_t)alaska_translate(g_dest[i]) != g_raw[i]) moved = 1;
    if (!moved) usleep(20 * 1000);
  }
  if (!moved) {
    printf("[copy_inc_handle] FAIL: no copy destination moved within 10 s\n");
    return 1;
  }
#endif
  printf("[copy_inc_handle] PASS: %d copies of %d handles in %lu ms, counts exact\n", n, NCHILD, ms);
  return 0;
}

#endif
