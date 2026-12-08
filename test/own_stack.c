// Integration test: a thread on a stack it made itself (a coroutine's) is not scanned from there.
//
// The barrier scans a stopped thread's stack from its stack pointer up to the top of the stack
// it registered with. On a coroutine's stack (makecontext/swapcontext) that range runs through
// unmapped memory or holds nothing of the thread's own stack, which still holds the caller's
// roots. Here main's own stack holds the only handle of an object at refcount 0 while main runs
// a coroutine for 1.5 s: the barriers must neither crash nor reclaim the object. Once main is
// back on its own stack and lets go of the handle, the object must be reclaimed -- so the test
// cannot pass with the GC simply off.

#include <alaska.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#if !ALASKA_ENABLE_CYCLE_COLLECTION

int main(void) {
  printf("[own_stack] ALASKA_ENABLE_CYCLE_COLLECTION is off; skipping.\n");
  return 0;
}

#else

#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

#define OBJ_SIZE 64
#define CO_MS 1500
#define RECLAIM_DEADLINE_MS 10000
#define POLL_MS 20
#define MASK 0x5a5a5a5a5a5a5a5aUL

static uintptr_t g_target;  // the object's handle ^ MASK, once main lets go
static volatile int g_listed;

static unsigned long now_ms(void) { return alaska_timestamp() / 1000000UL; }

// Overwrite the stack below the caller and the scratch registers.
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

// Barriers come while main is here, on the coroutine's stack.
static void coroutine(void) {
  unsigned long start = now_ms();
  while (now_ms() - start < CO_MS) usleep(1000);
}

// Runs the coroutine while this frame holds the object's handle, then lets go of it.
__attribute__((noinline)) static int run(void) {
  ucontext_t here, co;  // on this stack, not in a global the barrier scans
  size_t size = 1 << 20;
  void *stack = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (stack == MAP_FAILED) return 2;
  unsigned char *volatile h = (unsigned char *)halloc(OBJ_SIZE);
  for (int i = 0; i < OBJ_SIZE; i++) h[i] = 0xab;
  alaska_inc_refcount(h);
  alaska_dec_refcount(h);  // count 0: on the zero-count set
  getcontext(&co);
  co.uc_stack.ss_sp = stack;
  co.uc_stack.ss_size = size;
  co.uc_link = &here;
  makecontext(&co, coroutine, 0);
  swapcontext(&here, &co);
  int bad = 0;
  for (int i = 0; i < OBJ_SIZE; i++) bad += h[i] != 0xab;
  g_target = (uintptr_t)h ^ MASK;
  h = NULL;
  munmap(stack, size);
  return bad;
}

int main(void) {
  int bad = run();
  scrub();
  int rc = 0;
  if (bad == 2) {
    fprintf(stderr, "[own_stack] mmap failed\n");
    return 1;
  }
  if (bad || !listed()) {
    fprintf(stderr, "[own_stack] FAIL: the object only main's own stack held was reclaimed while "
                    "main ran on a coroutine's stack\n");
    rc = 1;
  }
  scrub();
  unsigned long start = now_ms();
  int reclaimed = 0;
  while (rc == 0 && !reclaimed && now_ms() - start < RECLAIM_DEADLINE_MS) {
    usleep(POLL_MS * 1000);
    reclaimed = !listed();
    scrub();
  }
  if (rc == 0 && !reclaimed) {
    fprintf(stderr, "[own_stack] FAIL: the object was not reclaimed within %dms of main being "
                    "back on its stack and letting go\n", RECLAIM_DEADLINE_MS);
    rc = 1;
  } else if (rc == 0) {
    printf("[own_stack] PASS: kept while main ran on a coroutine's stack for %dms; reclaimed "
           "%lums after it let go\n", CO_MS, now_ms() - start);
  }
  return rc;
}

#endif  // ALASKA_ENABLE_CYCLE_COLLECTION
