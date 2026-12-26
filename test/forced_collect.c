// alaska_collect_cycles() frees a garbage cycle when called right after the cycle's last outside
// reference goes. In a deferred-RC build that decrement is still logged then: the call applies
// the logs first, as the periodic barrier does, or the counts read still hold the cycle up and
// it finds nothing. And it reclaims in the same barrier, so what only the caller's own stack
// holds at refcount 0 must stay.
//
// a <-> b and h -> a, the edges written as integers and counted (see
// refcount_collect_cycle.c), h held from a global. Once a barrier has applied those counts, h
// lets go of a and the call follows at once.

#include <alaska.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#if !ALASKA_ENABLE_CYCLE_COLLECTION

int main(void) {
  printf("[forced_collect] ALASKA_ENABLE_CYCLE_COLLECTION is off; skipping.\n");
  return 0;
}

#else

#define OBJ_SIZE 64
#define CYCLE_LEN 2
#define DEADLINE_MS 10000
#define POLL_MS 20
#define MASK 0x5a5a5a5a5a5a5a5aUL

// The plain driver's objects are untyped: under the typed free the collector sees no edge
// between them, and must keep the cycle, each member's count as it was.
#if ALASKA_REFCOUNT_FREE_TYPED
#define FREED 0
#else
#define FREED CYCLE_LEN
#endif

// An integer store of a handle: ALASKA_REFCOUNT_STORE_DESIGN a counts it (an integer store
// increments what it stores), the other designs do not, so there it is counted by hand.
#if ALASKA_REFCOUNT_STORE_DESIGN_A
#define COUNT_INT_STORE(h) ((void)(h))
#else
#define COUNT_INT_STORE(h) alaska_inc_refcount(h)
#endif

static volatile uintptr_t g_h;
static uintptr_t g_target;  // the held object's handle ^ MASK
static uintptr_t g_cycle[CYCLE_LEN];  // the cycle's, ^ MASK
static volatile int g_listed;

static unsigned long now_ms(void) { return alaska_timestamp() / 1000000UL; }
static volatile uintptr_t *at(void *h) { return (volatile uintptr_t *)alaska_translate(h); }

__attribute__((noinline)) static void build(void) {
  void *a = halloc(OBJ_SIZE), *b = halloc(OBJ_SIZE), *h = halloc(OBJ_SIZE);
  if (a == NULL || b == NULL || h == NULL) {
    fprintf(stderr, "[forced_collect] halloc failed\n");
    exit(1);
  }
  at(a)[0] = (uintptr_t)b;
  COUNT_INT_STORE(b);
  at(b)[0] = (uintptr_t)a;
  COUNT_INT_STORE(a);
  at(h)[0] = (uintptr_t)a;
  COUNT_INT_STORE(a);
  g_h = (uintptr_t)h;
  g_cycle[0] = (uintptr_t)a ^ MASK;
  g_cycle[1] = (uintptr_t)b ^ MASK;
}

__attribute__((noinline)) static unsigned long count_of_a(void) {
  return alaska_get_refcount((void *)at((void *)g_h)[0]);
}

// h lets go of a: down to 1, a is a candidate (once applied, in a deferred build). No design
// decrements what the `= 0` store (tagged long) overwrites: that is by hand.
__attribute__((noinline)) static void drop(void) {
  void *a = (void *)at((void *)g_h)[0];
  at((void *)g_h)[0] = 0;
  alaska_dec_refcount(a);
}

// Overwrite the stack below the caller and the scratch registers (see own_stack.c).
__attribute__((noinline)) static void scrub(void) {
  volatile uintptr_t buf[2048];
  for (int i = 0; i < 2048; i++) buf[i] = (uintptr_t)i;
#if defined(__x86_64__)
  __asm__ volatile("xor %%eax, %%eax; xor %%ecx, %%ecx; xor %%edx, %%edx; xor %%esi, %%esi;"
                   "xor %%edi, %%edi; xor %%r8d, %%r8d; xor %%r9d, %%r9d; xor %%r10d, %%r10d;"
                   "xor %%r11d, %%r11d"
                   ::: "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "memory");
#endif
}

static void find_target(void *h) {
  if (((uintptr_t)h ^ MASK) == g_target) g_listed = 1;
}

// Is the object still on the zero-count set, i.e. not reclaimed?
__attribute__((noinline)) static int listed(void) {
  g_listed = 0;
  alaska_nullcount_map_foreach(find_target);
  return g_listed;
}

// The call, while this frame holds the only handle of an object at refcount 0. Nonzero if the
// call reclaimed it.
__attribute__((noinline)) static int collect_holding(unsigned long *freed) {
  unsigned char *volatile k = (unsigned char *)halloc(OBJ_SIZE);
  for (int i = 0; i < OBJ_SIZE; i++) k[i] = 0xab;
  alaska_inc_refcount(k);
  alaska_dec_refcount(k);  // count 0: on the zero-count set (once applied)
  *freed = alaska_collect_cycles();
  g_target = (uintptr_t)k ^ MASK;
  int bad = !listed();
  for (int i = 0; i < OBJ_SIZE; i++) bad += k[i] != 0xab;
  k = NULL;
  return bad;
}

int main(void) {
  unsigned long before = alaska_cycles_collected();
  build();
  scrub();
  unsigned long start = now_ms();
  while (count_of_a() != 2 && now_ms() - start < DEADLINE_MS) usleep(POLL_MS * 1000);
  if (count_of_a() != 2) {
    fprintf(stderr, "[forced_collect] FAIL: a's count is %lu, not 2, %dms on\n", count_of_a(),
        DEADLINE_MS);
    return 1;
  }

  drop();
  scrub();
  unsigned long freed = 0;
  int bad = collect_holding(&freed);
  unsigned long proved = alaska_cycles_collected() - before;
  if (freed != FREED) {
    fprintf(stderr,
        "[forced_collect] FAIL: the call freed %lu of the cycle's %d members, not %d (%lu proved "
        "garbage)\n",
        freed, CYCLE_LEN, FREED, proved);
    return 1;
  }
#if ALASKA_REFCOUNT_FREE_TYPED
  for (int i = 0; i < CYCLE_LEN; i++) {
    unsigned long count = alaska_get_refcount((void *)(g_cycle[i] ^ MASK));
    if (count == 1) continue;
    fprintf(stderr, "[forced_collect] FAIL: member %d of the untyped cycle: count %lu, not 1\n", i, count);
    return 1;
  }
#endif
  if (bad) {
    fprintf(stderr,
        "[forced_collect] FAIL: the call reclaimed an object at refcount 0 that the caller's "
        "stack held\n");
    return 1;
  }
  printf("[forced_collect] PASS: the call freed %d of the %d-member cycle\n", FREED, CYCLE_LEN);
  return 0;
}

#endif
