// The decrement barrier's slow path runs after the inlined decrement, in libalaska, where a barrier
// can stop the thread. A handle freed while still stored (free(buf[i]); buf[i] = p, MallocBench
// xmalloc and larson) is queued for the deferred-free drain; the store takes it to 0, and a barrier
// landing before the slow path frees it and puts its slot back on the handle free list. The slow
// path then set the nullcount hint (bit 63) in the free list's link, and the next allocation but one
// crashed in ShardedFreeList::pop. Here the slow path is called late by hand. Self-checks (on a
// broken runtime it crashes).

#include <alaska.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#if !ALASKA_ENABLE_CYCLE_COLLECTION
int main(void) {
  printf("[refcount_dec_stopped] ALASKA_ENABLE_CYCLE_COLLECTION is off; skipping.\n");
  return 0;
}
#else

#define N 16

void alaska_dec_refcount_slow(void *ptr, int new_count);

void *volatile g_keep[4 * N];

int main(void) {
  for (int i = 0; i < N; i++) {
    void *h = malloc(16);
    alaska_inc_refcount(h);          // stored once
    free(h);                         // queued for the drain, still stored
    alaska_dec_refcount(h);          // the overwrite's decrement: 1 -> 0
    alaska_collect_cycles();         // the drain frees h, its slot goes back on the free list
    alaska_dec_refcount_slow(h, 0);  // the slow path the barrier stopped before
  }
  for (int i = 0; i < 4 * N; i++) {
    char *p = (char *)malloc(16);
    if (p == NULL) return 1;
    p[0] = (char)i;
    g_keep[i] = p;
  }
  for (int i = 0; i < 4 * N; i++) {
    if (((char *)g_keep[i])[0] != (char)i) {
      fprintf(stderr, "[refcount_dec_stopped] FAIL: allocation %d overwritten\n", i);
      return 1;
    }
  }
  printf("[refcount_dec_stopped] PASS\n");
  return 0;
}
#endif
