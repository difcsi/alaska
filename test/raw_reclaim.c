// Integration test: an object a stopped thread uses through its raw address alone is not
// reclaimed under it.
//
// The GC frees an object at refcount 0 that no stopped thread has the handle of. A thread past a
// translation (compiled code after the handle's last use, a library handed the address) uses the
// object by its raw address alone. Here a holder thread keeps ONLY the raw address of an object
// at refcount 0 on the zero-count set, and reads it while the periodic barrier reclaims. It must
// not be reclaimed while held. Once the holder lets go and its stack is scrubbed, it must be
// reclaimed -- so this cannot pass by the reclaim not running at all.
//
// The handle and the raw address are kept in globals XORed with MASK, which look like neither.

#include <alaska.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#if !ALASKA_ENABLE_CYCLE_COLLECTION

int main(void) {
  printf("[raw_reclaim] ALASKA_ENABLE_CYCLE_COLLECTION is off; skipping.\n");
  return 0;
}

#else

#include <pthread.h>
#include <unistd.h>

#define OBJ_SIZE 64
#define HOLD_MS 1500
#define RECLAIM_DEADLINE_MS 10000
#define POLL_MS 20
#define MASK 0x5a5a5a5a5a5a5a5aUL

static uintptr_t g_target;  // the object's handle ^ MASK
static volatile int g_holding, g_release, g_released;
static volatile long g_bad;
static volatile int g_listed;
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

// The object, filled, at refcount 0 on the zero-count set.
__attribute__((noinline)) static void setup(void) {
  unsigned char *t = (unsigned char *)halloc(OBJ_SIZE);
  for (long i = 0; i < OBJ_SIZE; i++) t[i] = pattern(i);
  alaska_inc_refcount(t);
  alaska_dec_refcount(t);
  g_target = (uintptr_t)t ^ MASK;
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

__attribute__((noinline)) static void hold(void) {
  volatile unsigned char *raw = (unsigned char *)alaska_translate((void *)(g_target ^ MASK));
  g_holding = 1;
  long bad = 0;
  while (!g_release) {
    for (long i = 0; i < OBJ_SIZE; i++)
      if (raw[i] != pattern(i)) bad++;
    usleep(1000);
  }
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
  setup();
  scrub();

  pthread_t th;
  if (pthread_create(&th, NULL, holder, NULL) != 0) {
    fprintf(stderr, "[raw_reclaim] pthread_create failed\n");
    return 1;
  }
  while (!g_holding) usleep(1000);
  // The barrier could have reclaimed the object before the holder took its address.
  if (!listed()) {
    fprintf(stderr, "[raw_reclaim] FAIL: the object was reclaimed before the holder held it\n");
    return 1;
  }
  scrub();

  unsigned long start = now_ms();
  while (now_ms() - start < HOLD_MS) usleep(POLL_MS * 1000);
  int kept = listed();
  scrub();
  g_release = 1;
  while (!g_released) usleep(1000);

  int rc = 0;
  if (!kept) {
    fprintf(stderr, "[raw_reclaim] FAIL: the object was reclaimed while a thread used it by its "
                    "raw address\n");
    rc = 1;
  }
  if (g_bad != 0) {
    fprintf(stderr, "[raw_reclaim] FAIL: %ld byte(s) read through the raw address were wrong\n",
        (long)g_bad);
    rc = 1;
  }

  // Let go: now nothing holds it, and the next reclaim must free it.
  start = now_ms();
  int reclaimed = 0;
  while (kept && !reclaimed && now_ms() - start < RECLAIM_DEADLINE_MS) {
    usleep(POLL_MS * 1000);
    reclaimed = !listed();
    scrub();
  }
  if (kept && !reclaimed) {
    fprintf(stderr, "[raw_reclaim] FAIL: the object was not reclaimed within %dms of being let "
                    "go\n", RECLAIM_DEADLINE_MS);
    rc = 1;
  } else if (rc == 0) {
    printf("[raw_reclaim] PASS: kept for %dms while used by its raw address; reclaimed %lums "
           "after being let go\n", HOLD_MS, now_ms() - start);
  }

  pthread_barrier_wait(&g_done);
  pthread_join(th, NULL);
  return rc;
}

#endif  // ALASKA_ENABLE_CYCLE_COLLECTION
