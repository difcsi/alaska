// Integration test: the thread cache of a thread that has ended is deleted, and its heap pages
// (and handle slab) are taken by the caches made after it.
//
// Every thread allocating through the runtime gets a cache, which takes a heap page of its own
// for each size class it uses. Threads here run one after another, each allocating one object.
// Were their caches never deleted, each would take a fresh 2 MiB page (and a fresh handle slab),
// and a program that keeps starting short-lived threads would grow without bound.
//   1. Threads that leave nothing owed: the next thread must get the page the last one had.
//   2. Threads that free objects, which leaves deferred frees owed: their caches wait for a
//      barrier to drain them. Within 10 s a later thread must again get a page one of them had.
//   3. As 2, but the threads' last allocation and free are made by a key destructor that runs
//      after the runtime's has retired the cache: they must get a cache of their own, which is
//      retired in turn.

#include <alaska.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define ROUNDS 64
#define FREES 100
#define FREERS 16
#define DEADLINE_MS 10000
#define POLL_MS 50

static void *g_kept[ROUNDS + 2 * FREERS + 2 * (DEADLINE_MS / POLL_MS + 2)];
static int g_nkept;
static uintptr_t g_page;

static unsigned long now_ms(void) { return alaska_timestamp() / 1000000UL; }

// Allocate one object, keep it, and report the heap page it is on.
static void *alloc_one(void *arg) {
  (void)arg;
  void *h = halloc(64);
  *(volatile long *)alaska_translate(h) = 1;
  g_page = (uintptr_t)alaska_translate(h) >> 21;
  g_kept[g_nkept++] = h;
  return NULL;
}

// Allocate and free, so this thread's cache ends owing deferred frees.
static void *alloc_free(void *arg) {
  (void)arg;
  void *hs[FREES];
  for (int i = 0; i < FREES; i++) hs[i] = halloc(64);
  for (int i = 0; i < FREES; i++) hfree(hs[i]);
  return alloc_one(NULL);
}

static pthread_key_t g_late_key;

// A key made after the runtime's: its destructor runs after the runtime has retired the cache.
static void late(void *arg) {
  (void)arg;
  void *h = halloc(64);
  *(volatile long *)alaska_translate(h) = 2;
  hfree(h);
}

static void *alloc_free_late(void *arg) {
  pthread_setspecific(g_late_key, (void *)1);
  return alloc_free(arg);
}

static uintptr_t run(void *(*fn)(void *)) {
  pthread_t th;
  if (pthread_create(&th, NULL, fn, NULL) != 0) {
    fprintf(stderr, "[thread_cache_exit] pthread_create failed\n");
    exit(1);
  }
  pthread_join(th, NULL);
  return g_page;
}

int main(void) {
  uintptr_t first = run(alloc_one);
  int fresh = 0;
  for (int i = 1; i < ROUNDS; i++)
    if (run(alloc_one) != first) fresh++;
  if (fresh > 1) {
    fprintf(stderr, "[thread_cache_exit] FAIL: %d of %d threads that ended owing nothing left "
                    "their heap page to no one\n", fresh, ROUNDS - 1);
    return 1;
  }

  pthread_key_create(&g_late_key, late);
  void *(*freers[2])(void *) = {alloc_free, alloc_free_late};
  const char *what[2] = {"", " (freeing again from a later key destructor)"};
  for (int k = 0; k < 2; k++) {
    uintptr_t lo = (uintptr_t)-1, hi = 0;
    for (int i = 0; i < FREERS; i++) {
      uintptr_t p = run(freers[k]);
      if (p < lo) lo = p;
      if (p > hi) hi = p;
    }
    unsigned long start = now_ms();
    int reused = 0;
    while (!reused && now_ms() - start < DEADLINE_MS) {
      usleep(POLL_MS * 1000);
      uintptr_t p = run(alloc_one);
      reused = p == first || (p >= lo && p <= hi);
    }
    if (!reused) {
      fprintf(stderr, "[thread_cache_exit] FAIL: %dms after %d threads ended owing deferred "
                      "frees%s, their heap pages were still taken\n", DEADLINE_MS, FREERS, what[k]);
      return 1;
    }
  }
  for (int i = 0; i < g_nkept; i++) hfree(g_kept[i]);
  printf("[thread_cache_exit] PASS: %d threads reused one page; the pages of threads that ended "
         "owing frees, also from a later key destructor, were free again after a barrier\n", ROUNDS);
  return 0;
}
