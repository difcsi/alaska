// Integration test: objects are not moved while stopped threads hold their raw addresses -- the
// multithreaded stress counterpart of raw_holds.c.
//
// Several mutators each, round after round, allocate an object above a run of slots they then
// free (so compaction would move it), keep only its raw address -- the handle is kept XORed with
// MASK, so no stack or register pins it -- and write and verify through that address across many
// barriers while the periodic barrier compacts. At the end of a round the object is read through
// its handle and must hold every write. Any write lost to the old place, or a read of the poison
// compaction leaves there, fails the test.

#include <alaska.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#if !ALASKA_ENABLE_ANCHORAGE

int main(void) {
  printf("[raw_holds_mt] ALASKA_ENABLE_ANCHORAGE is off; skipping.\n");
  return 0;
}

#else

#include <pthread.h>
#include <unistd.h>

#define THREADS 4
#define OBJ_SIZE 400
#define FILLERS 64
#define ROUND_MS 600
#define RUN_MS 4000
#define MASK 0x5a5a5a5a5a5a5a5aUL

static volatile long g_bad, g_rounds, g_writes;

static unsigned long now_ms(void) { return alaska_timestamp() / 1000000UL; }
static unsigned char pattern(long seed, long i) { return (unsigned char)(seed * 31 + i * 7 + 3); }

__attribute__((noinline)) static uintptr_t make(long seed) {
  uintptr_t fillers[FILLERS];
  for (int i = 0; i < FILLERS; i++) fillers[i] = (uintptr_t)halloc(OBJ_SIZE) ^ MASK;
  unsigned char *t = (unsigned char *)halloc(OBJ_SIZE);
  for (long i = 0; i < OBJ_SIZE; i++) t[i] = pattern(seed, i);
  uintptr_t h = (uintptr_t)t ^ MASK;
  for (int i = 0; i < FILLERS; i++) hfree((void *)(fillers[i] ^ MASK));
  return h;
}

// Write and verify through the raw address alone for ROUND_MS, rewriting the object each pass.
__attribute__((noinline)) static long hold(uintptr_t h, long seed, long *bad) {
  unsigned char *raw = (unsigned char *)alaska_translate((void *)(h ^ MASK));
  long pass = 0;
  unsigned long start = now_ms();
  while (now_ms() - start < ROUND_MS) {
    pass++;
    for (long i = 0; i < OBJ_SIZE; i++) {
      if (raw[i] != pattern(seed + pass - 1, i)) (*bad)++;
      raw[i] = pattern(seed + pass, i);
    }
    usleep(500);
  }
  return pass;
}

__attribute__((noinline)) static long check(uintptr_t h, long seed) {
  unsigned char *t = (unsigned char *)(h ^ MASK);
  long bad = 0;
  for (long i = 0; i < OBJ_SIZE; i++)
    if (t[i] != pattern(seed, i)) bad++;
  hfree(t);
  return bad;
}

static void *mutator(void *arg) {
  long seed = (long)(uintptr_t)arg * 1000003;
  long bad = 0, rounds = 0, writes = 0;
  unsigned long start = now_ms();
  while (now_ms() - start < RUN_MS) {
    uintptr_t h = make(seed);
    long passes = hold(h, seed, &bad);
    bad += check(h, seed + passes);
    writes += passes;
    seed += passes + 1;
    rounds++;
  }
  __atomic_fetch_add(&g_bad, bad, __ATOMIC_RELAXED);
  __atomic_fetch_add(&g_rounds, rounds, __ATOMIC_RELAXED);
  __atomic_fetch_add(&g_writes, writes, __ATOMIC_RELAXED);
  return NULL;
}

int main(void) {
  pthread_t th[THREADS];
  for (long i = 0; i < THREADS; i++) {
    if (pthread_create(&th[i], NULL, mutator, (void *)(uintptr_t)(i + 1)) != 0) {
      fprintf(stderr, "[raw_holds_mt] pthread_create failed\n");
      return 1;
    }
  }
  for (int i = 0; i < THREADS; i++) pthread_join(th[i], NULL);

  if (g_bad != 0) {
    fprintf(stderr, "[raw_holds_mt] FAIL: %ld byte(s) wrong through raw addresses (%d threads, "
                    "%ld rounds, %ld passes)\n", (long)g_bad, THREADS, (long)g_rounds, (long)g_writes);
    return 1;
  }
  printf("[raw_holds_mt] PASS: %d threads, %ld rounds, %ld passes through raw addresses intact\n",
      THREADS, (long)g_rounds, (long)g_writes);
  return 0;
}

#endif  // ALASKA_ENABLE_ANCHORAGE
