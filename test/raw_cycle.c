// Integration test: a garbage cycle one of whose members a stopped thread uses through its raw
// address alone is not collected under it.
//
// The cycle collector proves a cycle garbage when no member has a count from outside it and none
// is pinned by a handle on a stopped thread. A thread past a translation uses an object by its raw
// address alone, and through it the objects it names. Here a <-> b is a garbage cycle and a holder
// thread keeps ONLY the raw address of a. The collector must run while a is held (the candidates
// drain) and collect nothing; the holder then follows a's word to b, which must be intact. Once
// the holder lets go and its stack is scrubbed, the cycle must be collected -- so this cannot pass
// by the collector not running at all.
//
// The handle of a is kept in a global XORed with MASK, which looks like neither a handle nor an
// address; b's handle is only in a's first word.

#include <alaska.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#if !ALASKA_ENABLE_CYCLE_COLLECTION

int main(void) {
  printf("[raw_cycle] ALASKA_ENABLE_CYCLE_COLLECTION is off; skipping.\n");
  return 0;
}

#else

#include <pthread.h>
#include <unistd.h>

#define OBJ_SIZE 64
#define DEADLINE_MS 10000
#define POLL_MS 20
#define MASK 0x5a5a5a5a5a5a5a5aUL

static uintptr_t g_a;  // a's handle ^ MASK
static volatile int g_holding, g_release, g_released;
static volatile long g_bad;
static pthread_barrier_t g_done;

static unsigned char pattern(long i) { return (unsigned char)(i * 7 + 3); }
static unsigned long now_ms(void) { return alaska_timestamp() / 1000000UL; }

// Overwrite the stack below the caller and the scratch registers, so no dead copy of a raw
// address or handle is left where the barrier's conservative scan would find it.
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

// a <-> b, each filled past its first word, each counted once (by the other), both candidates.
// The edges are written as integers through the translations so the compiler's store barriers
// leave the counts to the explicit calls.
__attribute__((noinline)) static void setup(void) {
  void *a = halloc(OBJ_SIZE), *b = halloc(OBJ_SIZE);
  volatile uintptr_t *ra = (volatile uintptr_t *)alaska_translate(a);
  volatile uintptr_t *rb = (volatile uintptr_t *)alaska_translate(b);
  for (long i = 8; i < OBJ_SIZE; i++) {
    ((volatile unsigned char *)ra)[i] = pattern(i);
    ((volatile unsigned char *)rb)[i] = pattern(i);
  }
  ra[0] = (uintptr_t)b;
  rb[0] = (uintptr_t)a;
  alaska_inc_refcount(b);
  alaska_inc_refcount(a);
  alaska_inc_refcount(a); alaska_dec_refcount(a);
  alaska_inc_refcount(b); alaska_dec_refcount(b);
  g_a = (uintptr_t)a ^ MASK;
}

// An external reference to a that comes and goes: buffers a as a candidate again.
__attribute__((noinline)) static void touch(void) {
  void *a = (void *)(g_a ^ MASK);
  alaska_inc_refcount(a);
  alaska_dec_refcount(a);
}

__attribute__((noinline)) static long check(volatile unsigned char *raw) {
  long bad = 0;
  for (long i = 8; i < OBJ_SIZE; i++)
    if (raw[i] != pattern(i)) bad++;
  return bad;
}

__attribute__((noinline)) static void hold(void) {
  volatile unsigned char *ra = (unsigned char *)alaska_translate((void *)(g_a ^ MASK));
  g_holding = 1;
  long bad = 0;
  while (!g_release) {
    bad += check(ra);
    usleep(1000);
  }
  // Still holding a: b, which a names, is part of what this thread is using.
  void *b = *(void *volatile *)ra;
  if (alaska_get_refcount(b) != 1) bad += 1000;
  else bad += check((volatile unsigned char *)alaska_translate(b));
  g_bad = bad;
}

static void *holder(void *arg) {
  (void)arg;
  hold();
  scrub();
  g_released = 1;
  pthread_barrier_wait(&g_done);
  return NULL;
}

int main(void) {
  pthread_barrier_init(&g_done, NULL, 2);
  unsigned long before = alaska_cycles_collected();
  setup();
  scrub();

  pthread_t th;
  if (pthread_create(&th, NULL, holder, NULL) != 0) {
    fprintf(stderr, "[raw_cycle] pthread_create failed\n");
    return 1;
  }
  while (!g_holding) usleep(1000);
  if (alaska_cycles_collected() != before) {
    fprintf(stderr, "[raw_cycle] FAIL: the cycle was collected before the holder held it\n");
    return 1;
  }

  // Wait for a collection to take the candidates while a is held, then one more second.
  unsigned long start = now_ms();
  while (alaska_cycle_candidate_count() != 0 && now_ms() - start < DEADLINE_MS)
    usleep(POLL_MS * 1000);
  int ran = alaska_cycle_candidate_count() == 0;
  usleep(1000 * 1000);
  unsigned long held_collected = alaska_cycles_collected() - before;
  scrub();
  g_release = 1;
  while (!g_released) usleep(1000);

  int rc = 0;
  if (!ran) {
    fprintf(stderr, "[raw_cycle] FAIL: no collection ran within %dms\n", DEADLINE_MS);
    rc = 1;
  }
  if (held_collected != 0) {
    fprintf(stderr, "[raw_cycle] FAIL: %lu member(s) collected while a thread used a by its raw "
                    "address\n", held_collected);
    rc = 1;
  }
  if (g_bad != 0) {
    fprintf(stderr, "[raw_cycle] FAIL: the holder found a or b %s\n",
        g_bad >= 1000 ? "freed" : "changed");
    rc = 1;
  }

  // Let go: the cycle is garbage, and once a candidate again it must be collected.
  touch();
  scrub();
  start = now_ms();
  unsigned long collected = 0;
  while (rc == 0 && collected < 2 && now_ms() - start < DEADLINE_MS) {
    usleep(POLL_MS * 1000);
    collected = alaska_cycles_collected() - before;
  }
  if (rc == 0 && collected < 2) {
    fprintf(stderr, "[raw_cycle] FAIL: the cycle was not collected within %dms of being let "
                    "go\n", DEADLINE_MS);
    rc = 1;
  } else if (rc == 0) {
    printf("[raw_cycle] PASS: not collected while a member was used by its raw address; "
           "collected %lums after being let go\n", now_ms() - start);
  }

  pthread_barrier_wait(&g_done);
  pthread_join(th, NULL);
  return rc;
}

#endif  // ALASKA_ENABLE_CYCLE_COLLECTION
