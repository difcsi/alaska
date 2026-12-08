// Shared by the escape tests: an object compaction would move (freed fillers below
// it), reached only through a global, handed to escape_lib.c's functions, which
// write 1..STEPS into it over ~1 s while barriers run. The object must be held for
// the whole call: every write must land in the object the handle names after it.
// A control object next to it, which nothing holds, must move in the meantime, or
// the test proves nothing.
#include <alaska.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif
int escape_vfill(int n, ...);
long escape_fill(char *p, int n);
#ifdef __cplusplus
}
#endif

#define OBJ_SIZE 1200
#define FILLERS 256
#define STEPS 40
#define MASK 0x5a5a5a5a5a5a5a5aUL

char *g_target;
char *g_control;
static uintptr_t g_raw, g_control_raw;  // addresses before the call, ^ MASK: no barrier finds them
static uintptr_t g_fillers[FILLERS];

__attribute__((noinline)) static void setup(void) {
  for (int i = 0; i < FILLERS; i++) g_fillers[i] = (uintptr_t)malloc(OBJ_SIZE) ^ MASK;
  g_target = (char *)malloc(OBJ_SIZE);
  g_control = (char *)malloc(OBJ_SIZE);
  memset(g_target, 0, OBJ_SIZE);
  for (int i = 0; i < FILLERS; i++) free((void *)(g_fillers[i] ^ MASK));
  g_raw = (uintptr_t)alaska_translate(g_target) ^ MASK;
  g_control_raw = (uintptr_t)alaska_translate(g_control) ^ MASK;
}

// Leave no copy of the handle on the stack or in a caller-saved register.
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

__attribute__((noinline)) static int in_place(void) {
  return ((uintptr_t)alaska_translate(g_target) ^ MASK) == g_raw;
}

// 0 if the call got an address and all its writes landed in the object.
__attribute__((noinline)) static int check(const char *what, long ret) {
  if (ret == -1) {
    printf("[%s] FAIL: the library got a handle, not an address\n", what);
    return 1;
  }
  if (ret != STEPS) {
    printf("[%s] FAIL: the call returned %ld\n", what, ret);
    return 1;
  }
  int lost = 0;
  for (int i = 0; i < STEPS; i++)
    if (g_target[i] != (char)(i + 1)) lost++;
  if (lost) {
    printf("[%s] FAIL: %d of %d writes lost: the object %s while the library held its address\n",
        what, lost, STEPS, in_place() ? "was freed" : "moved");
    return 1;
  }
#if ALASKA_ENABLE_ANCHORAGE
  if (((uintptr_t)alaska_translate(g_control) ^ MASK) == g_control_raw) {
    printf("[%s] FAIL: the control object did not move during the call: is compaction running?\n", what);
    return 1;
  }
#endif
  printf("[%s] PASS\n", what);
  return 0;
}

