// free(set[i]) then set[i] = malloc(): the store decrements the freed handle it overwrites. A
// barrier between the two that recycled the freed slot gave it to that malloc, so the store's
// increment and its decrement of the old value landed on the same new object: stored once,
// counted 0 (the next overwrite wrapped it to 16383, "Freeing handle ... refcount 16383" in
// MallocBench larson / mstress). Self-checks.

#include <alaska.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#if !ALASKA_ENABLE_CYCLE_COLLECTION
int main(void) {
  printf("[refcount_free_store] ALASKA_ENABLE_CYCLE_COLLECTION is off; skipping.\n");
  return 0;
}
#else

#define N 64

void **volatile g_set;  // escapes, so the slots hold handles (not kept raw)

int main(void) {
  void **set = (void **)calloc(N, sizeof(void *));
  if (set == NULL) return 1;
  g_set = set;
  for (int i = 0; i < N; i++) set[i] = malloc(16);
  int bad = 0;
  for (int i = 0; i < N; i++) {
    free(set[i]);
    alaska_collect_cycles();  // a barrier between the free and the overwrite
    set[i] = malloc(16);
    alaska_collect_cycles();  // a deferred-RC build applies the store's logged changes
    unsigned long c = alaska_get_refcount(set[i]);
    if (c != 1) {
      fprintf(stderr, "[refcount_free_store] FAIL: set[%d] = %lx stored once, count %lu\n", i,
              (unsigned long)(uintptr_t)set[i], c);
      bad++;
    }
  }
  for (int i = 0; i < N; i++) free(set[i]);
  free(set);
  if (bad) return 1;
  printf("[refcount_free_store] PASS\n");
  return 0;
}
#endif
