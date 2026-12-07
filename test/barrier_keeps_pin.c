// Integration test: a barrier does not take away a pin the program set with alaska_pin.
//
// The program pins an object and keeps its raw address, as it would to hand the object to a
// library or to asynchronous I/O. Its handle sits on the stack across a few barriers, which hold
// every handle on a stopped thread and let go of them after, and then only in a global (XORed, so
// no barrier finds it). The object sits above freed slots, so compaction would move it were it not
// pinned. It must stay pinned and in place until the program unpins it, and then move -- so this
// cannot pass by compaction not running at all.
#include <alaska.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#if !ALASKA_ENABLE_ANCHORAGE

int main(void) {
  printf("[barrier_keeps_pin] ALASKA_ENABLE_ANCHORAGE is off; skipping.\n");
  return 0;
}

#else

#include <unistd.h>

extern void alaska_pin(void *);
extern void alaska_unpin(void *);
extern int alaska_is_pinned(void *);

#define OBJ_SIZE 1200
#define FILLERS 256
#define WAIT_MS 3000
#define MASK 0x5a5a5a5a5a5a5a5aUL

static uintptr_t g_target;  // handle ^ MASK
static uintptr_t g_raw;     // raw address at pin time ^ MASK
static uintptr_t g_fillers[FILLERS];

static unsigned long now_ms(void) { return alaska_timestamp() / 1000000UL; }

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
  for (int i = 0; i < FILLERS; i++) g_fillers[i] = (uintptr_t)malloc(OBJ_SIZE) ^ MASK;
  void *t = malloc(OBJ_SIZE);
  alaska_pin(t);
  g_raw = (uintptr_t)alaska_translate(t) ^ MASK;
  g_target = (uintptr_t)t ^ MASK;
  for (int i = 0; i < FILLERS; i++) free((void *)(g_fillers[i] ^ MASK));
}

// Keep the handle on this frame while barriers run.
__attribute__((noinline)) static void on_stack(void) {
  void *volatile h = (void *)(g_target ^ MASK);
  usleep(300 * 1000);
  (void)h;
}

__attribute__((noinline)) static int pinned(void) { return alaska_is_pinned((void *)(g_target ^ MASK)); }
__attribute__((noinline)) static int in_place(void) {
  return ((uintptr_t)alaska_translate((void *)(g_target ^ MASK)) ^ MASK) == g_raw;
}

int main(void) {
  setup();
  scrub();
  if (!pinned()) { printf("[barrier_keeps_pin] FAIL: not pinned right after alaska_pin\n"); return 1; }
  on_stack();
  scrub();
  unsigned long t0 = now_ms();
  int ok_pin = 1, ok_place = 1;
  while (now_ms() - t0 < WAIT_MS) {
    if (!pinned()) ok_pin = 0;
    if (!in_place()) ok_place = 0;
    usleep(20 * 1000);
  }
  if (!ok_pin || !ok_place) {
    printf("[barrier_keeps_pin] FAIL: pinned object %s%s\n", ok_pin ? "" : "lost its pin",
           ok_place ? "" : (ok_pin ? "moved" : " and moved"));
    return 1;
  }
  // Unpinned, it may move again: compaction is running.
  alaska_unpin((void *)(g_target ^ MASK));
  scrub();
  t0 = now_ms();
  while (in_place() && now_ms() - t0 < 10000) usleep(20 * 1000);
  if (in_place()) { printf("[barrier_keeps_pin] FAIL: not moved within 10 s of alaska_unpin\n"); return 1; }
  printf("[barrier_keeps_pin] PASS: pinned and in place for %d ms across barriers, moved %lu ms after alaska_unpin\n",
         WAIT_MS, now_ms() - t0);
  return 0;
}

#endif
