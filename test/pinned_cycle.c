// A garbage cycle that a stack slot still names when the collector traces it is kept, as it must
// be: the barrier pins what the stacks hold. Once that slot is gone the cycle is garbage, though
// no count changed to make a member a candidate again. It must still be collected.
//
// a <-> b is built as in refcount_collect_cycle.c (edges written as integers and counted, then
// a decrement to a non-zero count buffers each member). A frame keeps a's handle in a
// stack slot while the background collector drains the candidates, then returns.

#include <alaska.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#if !ALASKA_ENABLE_CYCLE_COLLECTION

int main(void) {
  printf("[pinned_cycle] ALASKA_ENABLE_CYCLE_COLLECTION is off; skipping.\n");
  return 0;
}

#else

#define OBJ_SIZE 64
#define CYCLE_LEN 2
#define DEADLINE_MS 10000
#define POLL_MS 20

// An integer store of a handle: ALASKA_REFCOUNT_STORE_DESIGN a counts it (an integer store
// increments what it stores), the other designs do not, so there it is counted by hand.
#if ALASKA_REFCOUNT_STORE_DESIGN_A
#define COUNT_INT_STORE(h, slot) ((void)(h))
#else
#define COUNT_INT_STORE(h, slot) alaska_inc_refcount_slot(h, (void *)(slot))
#endif

static unsigned long now_ms(void) { return alaska_timestamp() / 1000000UL; }

__attribute__((noinline)) static void *build_garbage_cycle(void) {
  void *a = halloc(OBJ_SIZE);
  void *b = halloc(OBJ_SIZE);
  if (a == NULL || b == NULL) {
    fprintf(stderr, "[pinned_cycle] halloc failed\n");
    exit(1);
  }
  volatile uintptr_t *ba = (volatile uintptr_t *)alaska_translate(a);
  volatile uintptr_t *bb = (volatile uintptr_t *)alaska_translate(b);
  ba[0] = (uintptr_t)b;
  bb[0] = (uintptr_t)a;
  COUNT_INT_STORE(b, &ba[0]);
  COUNT_INT_STORE(a, &bb[0]);
  alaska_inc_refcount(a); alaska_dec_refcount(a);
  alaska_inc_refcount(b); alaska_dec_refcount(b);
  return a;
}

// Hold a in a stack slot until a collection has traced the cycle and dropped its candidates,
// and a little longer. Returns 0 if nothing was collected meanwhile.
__attribute__((noinline)) static int hold_while_traced(unsigned long before) {
  volatile uintptr_t slot = (uintptr_t)build_garbage_cycle();
  unsigned long start = now_ms();
  while (alaska_cycle_candidate_count() > 0 && now_ms() - start < DEADLINE_MS)
    usleep(POLL_MS * 1000);
  if (alaska_cycle_candidate_count() > 0) {
    fprintf(stderr, "[pinned_cycle] FAIL: the candidates were not traced within %dms\n",
        DEADLINE_MS);
    return 1;
  }
  usleep(1500 * 1000);  // more collections, a still held
  if (alaska_cycles_collected() != before) {
    fprintf(stderr, "[pinned_cycle] FAIL: the cycle was collected while a stack slot held a\n");
    return 1;
  }
  slot = 0;
  return 0;
}

// Overwrite the dead frames' words, so no stale copy of a's handle pins it (see
// refcount_collect_cycle.c).
__attribute__((noinline)) static void scrub_stack(void) {
  volatile uintptr_t buf[1024];
  for (int i = 0; i < 1024; i++) buf[i] = (uintptr_t)i;
}

int main(void) {
  unsigned long before = alaska_cycles_collected();
  if (hold_while_traced(before)) return 1;
  scrub_stack();

  unsigned long start = now_ms(), collected = 0;
  while (collected < CYCLE_LEN && now_ms() - start < DEADLINE_MS) {
    usleep(POLL_MS * 1000);
    collected = alaska_cycles_collected() - before;
  }
  if (collected < CYCLE_LEN) {
    fprintf(stderr,
        "[pinned_cycle] FAIL: %lu of %d members collected %lums after the stack let go of a\n",
        collected, CYCLE_LEN, now_ms() - start);
    return 1;
  }
  printf("[pinned_cycle] PASS: collected %lums after the stack let go\n", now_ms() - start);
  return 0;
}

#endif
