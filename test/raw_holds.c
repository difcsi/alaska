// Integration test: an object is not moved while a stopped thread holds its raw address.
//
// A thread that has translated a handle -- the runtime's own C++, a library such as libc, or a
// language extension -- keeps the object's raw backing address in a register or on its stack. The
// barrier stops it there, and compaction may then move the object: the thread resumes and reads or
// writes the old place. Here a holder thread keeps ONLY the raw address of an object (the handle is
// on no stack or register of any thread, so nothing pins it) and reads and writes through it while
// the periodic barrier compacts. The object sits above a run of freed slots in its page, so it
// would move. It must not move while held, and every write made through the raw address must be
// there when the object is read through its handle. Once the holder lets go and its stack is
// scrubbed, the object must move -- so this cannot pass by compaction not running at all.
//
// The handle and the raw address are kept in globals XORed with MASK, which look like neither.

#include <alaska.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#if !ALASKA_ENABLE_ANCHORAGE

int main(void) {
  printf("[raw_holds] ALASKA_ENABLE_ANCHORAGE is off; skipping.\n");
  return 0;
}

#else

#include <pthread.h>
#include <unistd.h>

#define OBJ_SIZE 1200
#define FILLERS 256
#define HOLD_MS 1500
#define MOVE_DEADLINE_MS 10000
#define POLL_MS 20
#define MASK 0x5a5a5a5a5a5a5a5aUL

static uintptr_t g_target;  // the object's handle ^ MASK
static uintptr_t g_raw;     // its raw address when the holder took it ^ MASK
static uintptr_t g_fillers[FILLERS];

static volatile int g_holding, g_release, g_released;
static volatile long g_bad, g_writes;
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

__attribute__((noinline)) static void setup(void) {
  for (int i = 0; i < FILLERS; i++) g_fillers[i] = (uintptr_t)halloc(OBJ_SIZE) ^ MASK;
  unsigned char *t = (unsigned char *)halloc(OBJ_SIZE);
  for (long i = 0; i < OBJ_SIZE; i++) t[i] = pattern(i);
  g_target = (uintptr_t)t ^ MASK;
}

// Free the slots below the target, so compaction has somewhere to move it.
__attribute__((noinline)) static void free_fillers(void) {
  for (int i = 0; i < FILLERS; i++) hfree((void *)(g_fillers[i] ^ MASK));
}

// Is the object where the holder found it? Compared masked, so the raw address is never whole here.
__attribute__((noinline)) static int at_held_place(void) {
  return ((uintptr_t)alaska_translate((void *)(g_target ^ MASK)) ^ MASK) == g_raw;
}

// Read the object through its handle: does it hold every write made through the raw address?
__attribute__((noinline)) static long check_through_handle(long writes) {
  unsigned char *t = (unsigned char *)(g_target ^ MASK);
  long bad = 0;
  if (*(volatile long *)t != writes) bad++;
  for (long i = sizeof(long); i < OBJ_SIZE; i++)
    if (t[i] != pattern(i)) bad++;
  return bad;
}

__attribute__((noinline)) static void hold(void) {
  unsigned char *raw = (unsigned char *)alaska_translate((void *)(g_target ^ MASK));
  g_raw = (uintptr_t)raw ^ MASK;
  g_holding = 1;
  long writes = 0, bad = 0;
  while (!g_release) {
    for (long i = sizeof(long); i < OBJ_SIZE; i++)
      if (raw[i] != pattern(i)) bad++;
    *(volatile long *)raw = ++writes;
    usleep(1000);
  }
  g_bad = bad;
  g_writes = writes;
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
    fprintf(stderr, "[raw_holds] pthread_create failed\n");
    return 1;
  }
  while (!g_holding) usleep(1000);

  // The barrier thread could have moved the object before the holder took its address: then the
  // holder's address is stale before the test begins. Nothing has been freed yet, so it is rare.
  if (!at_held_place()) {
    fprintf(stderr, "[raw_holds] FAIL: the object moved before the holder held it\n");
    return 1;
  }
  scrub();

  free_fillers();
  scrub();
  unsigned long start = now_ms();
  while (now_ms() - start < HOLD_MS) usleep(POLL_MS * 1000);

  int stayed = at_held_place();
  scrub();
  g_release = 1;
  while (!g_released) usleep(1000);

  long bad = g_bad + check_through_handle(g_writes);
  scrub();
  int rc = 0;
  if (!stayed) {
    fprintf(stderr, "[raw_holds] FAIL: the object was moved while a thread held its raw address\n");
    rc = 1;
  }
  if (bad != 0) {
    fprintf(stderr, "[raw_holds] FAIL: %ld byte(s) read or written through the raw address were "
                    "wrong (of %ld writes)\n", bad, (long)g_writes);
    rc = 1;
  }

  // Let go: now nothing holds it, and the next compaction must move it.
  start = now_ms();
  int moved = 0;
  while (!moved && now_ms() - start < MOVE_DEADLINE_MS) {
    usleep(POLL_MS * 1000);
    moved = !at_held_place();
    scrub();
  }
  if (!moved) {
    fprintf(stderr, "[raw_holds] FAIL: the object did not move within %dms of being let go\n",
        MOVE_DEADLINE_MS);
    rc = 1;
  } else if (rc == 0) {
    printf("[raw_holds] PASS: held for %dms (%ld writes) without moving; moved %lums after "
           "being let go\n", HOLD_MS, (long)g_writes, now_ms() - start);
  }

  pthread_barrier_wait(&g_done);
  pthread_join(th, NULL);
  return rc;
}

#endif  // ALASKA_ENABLE_ANCHORAGE
