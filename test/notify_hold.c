// Integration test: an object liballocs is told about stays in place while liballocs has its address.
//
// halloc, hrealloc and hfree hand liballocs the object's raw address (__liballocs_notify_alaska_*),
// and liballocs writes the object's lifetime insert through it, or looks up its handle by it, after
// taking its own locks. Under liballocs every system call is trapped, and a barrier scans a
// thread parked in one from the stack pointer systrap saved (__systrap_current_saved_sp), without
// its registers, which are the trap's: a handle the runtime keeps only in a register across the
// call is not found. This program stands in for liballocs. It defines both, and in each
// notification it parks as a trapped call would, its stack scanned from the caller's frame up,
// while barriers run, and then writes through the address or looks the handle up by it. The object
// sits above freed slots, so compaction would move it. It must stay put through the notification,
// and the allocated ones move once it is over, so the test cannot pass with compaction off.
//
// With ALASKA_ENABLE_LIBALLOCS libalaska types its objects itself, and liballocs hears only of new
// objects: halloc's, and the new one of an hrealloc that crosses between huge and sized. A
// handle-to-handle hrealloc and hfree tell it nothing, so those checks are skipped, and an hrealloc
// from a huge object to a sized one is checked instead.
#include <alaska.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#if !ALASKA_ENABLE_ANCHORAGE

int main(void) {
  printf("[notify_hold] ALASKA_ENABLE_ANCHORAGE is off; skipping.\n");
  return 0;
}

#else

#include <unistd.h>

#define FILLERS 256
#define ALLOC_SIZE 1200
#define FREE_SIZE 600
#define REALLOC_FROM 100
#define REALLOC_TO 2000
#define HUGE_FROM 100000  // above alaska's huge-object threshold (0xFFFF)
#define PARK_MS 1500
#define MOVE_DEADLINE_MS 10000
#define MASK 0x5a5a5a5a5a5a5a5aUL
#define MARK 0x1234567887654321UL
#define POISON 0xF0F0F0F0F0F0F0F0UL

static __thread void *saved_sp;  // set: parked in a "trapped system call"
void *__systrap_current_saved_sp(void) { return saved_sp; }

extern void *alaska_handle_for(void *backing);

static uintptr_t fillers[FILLERS];  // handle ^ MASK
static int armed;                   // the next notification parks
static uintptr_t base_seen;         // the address it was given
static int moved_during;            // poison there once it was done parking
static uintptr_t handle_seen;       // the handle found by it then, ^ MASK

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

__attribute__((noinline)) static void fill(size_t size) {
  for (int i = 0; i < FILLERS; i++) fillers[i] = (uintptr_t)malloc(size) ^ MASK;
}

// The object is above the fillers: free them, park while barriers run, then write through the
// address, as liballocs writes the insert.
__attribute__((noinline)) static void notified(void *base, void *sp) {
  for (int i = 0; i < FILLERS; i++) free((void *)(fillers[i] ^ MASK));
  saved_sp = sp;
  unsigned long t0 = now_ms();
  while (now_ms() - t0 < PARK_MS) usleep(10 * 1000);
  saved_sp = NULL;
  moved_during = *(volatile uint64_t *)base == POISON;
  handle_seen = (uintptr_t)alaska_handle_for(base) ^ MASK;
  *(volatile uint64_t *)base = MARK;
  base_seen = (uintptr_t)base;
}

// The caller's stack pointer at the call: everything this frame and those below it save,
// registers included, is not scanned.
void __liballocs_notify_alaska_alloc(void *base, unsigned long size) {
  if (!armed) return;
  armed = 0;
  notified(base, (char *)__builtin_frame_address(0) + 16);
}

void __liballocs_notify_alaska_realloc(void *old_base, void *new_base, unsigned long size) {
  if (!armed) return;
  armed = 0;
  notified(new_base, (char *)__builtin_frame_address(0) + 16);
}

void __liballocs_notify_alaska_free(void *base) {
  if (!armed) return;
  armed = 0;
  notified(base, (char *)__builtin_frame_address(0) + 16);
}

static uintptr_t held[2];   // handle ^ MASK
static uintptr_t bases[2];  // address in the notification

__attribute__((noinline)) static int check(const char *what, int i, void *h) {
  uintptr_t now = (uintptr_t)alaska_translate(h);
  uint64_t first = *(volatile uint64_t *)now;
  held[i] = (uintptr_t)h ^ MASK;
  bases[i] = base_seen;
  if (base_seen == 0) {
    printf("[notify_hold] FAIL: %s: no notification\n", what);
    return 0;
  }
  if (moved_during || now != base_seen || first != MARK) {
    printf("[notify_hold] FAIL: %s: the object moved while liballocs had its address "
           "(%#lx -> %#lx, first word %#lx, not %#lx)\n",
        what, (unsigned long)base_seen, (unsigned long)now, (unsigned long)first, MARK);
    return 0;
  }
  printf("[notify_hold] %s: in place through the notification\n", what);
  base_seen = 0;
  return 1;
}

// Nothing but hrealloc and hfree has the handle during the call: main's copy of it would be found.
__attribute__((noinline)) static uintptr_t grow(uintptr_t h) {
  return (uintptr_t)realloc((void *)(h ^ MASK), REALLOC_TO) ^ MASK;
}

__attribute__((noinline)) static void release(uintptr_t h) { free((void *)(h ^ MASK)); }

// The handle the object is looked up by at its address.
__attribute__((noinline)) static uintptr_t found_by(uintptr_t h) {
  return (uintptr_t)alaska_handle_for(alaska_translate((void *)(h ^ MASK))) ^ MASK;
}

__attribute__((noinline)) static int in_place(int i) {
  return (uintptr_t)alaska_translate((void *)(held[i] ^ MASK)) == bases[i];
}

int main(void) {
  int ok = 1;

#if ALASKA_ENABLE_LIBALLOCS
  // Before the halloc check: after it, the new object lands where compaction never moves it.
  printf("[notify_hold] hrealloc (handle to handle): skipped, it tells liballocs nothing with "
         "ALASKA_ENABLE_LIBALLOCS\n");
  uintptr_t b = (uintptr_t)malloc(HUGE_FROM) ^ MASK;
  fill(REALLOC_TO);
  scrub();
  armed = 1;
  b = grow(b);
  ok &= check("hrealloc (huge to sized)", 1, (void *)(b ^ MASK));

  printf("[notify_hold] hfree: skipped, it tells liballocs nothing with ALASKA_ENABLE_LIBALLOCS\n");
#endif

  fill(ALLOC_SIZE);
  armed = 1;
  void *a = malloc(ALLOC_SIZE);
  ok &= check("halloc", 0, a);
  a = NULL;

#if !ALASKA_ENABLE_LIBALLOCS
  uintptr_t b = (uintptr_t)malloc(REALLOC_FROM) ^ MASK;
  fill(REALLOC_TO);
  scrub();
  armed = 1;
  b = grow(b);
  ok &= check("hrealloc", 1, (void *)(b ^ MASK));

  fill(FREE_SIZE);
  uintptr_t c = (uintptr_t)malloc(FREE_SIZE) ^ MASK;
  uintptr_t c_handle = found_by(c);
  scrub();
  armed = 1;
  release(c);
  if (base_seen == 0) {
    printf("[notify_hold] FAIL: hfree: no notification\n");
    ok = 0;
  } else if (moved_during || handle_seen != c_handle) {
    printf("[notify_hold] FAIL: hfree: the object moved while liballocs had its address "
           "(its handle there %#lx, not %#lx)\n",
        (unsigned long)(handle_seen ^ MASK), (unsigned long)(c_handle ^ MASK));
    ok = 0;
  } else {
    printf("[notify_hold] hfree: in place through the notification\n");
  }
#endif
  if (!ok) return 1;

  // Let go of both: each must move now, or compaction was never going to move it.
  scrub();
  unsigned long t0 = now_ms();
  while (in_place(0) || in_place(1)) {
    if (now_ms() - t0 > MOVE_DEADLINE_MS) {
      printf("[notify_hold] FAIL: not moved %d s after the notifications (halloc's %s, "
             "hrealloc's %s): compaction is not running, the test proves nothing\n",
          MOVE_DEADLINE_MS / 1000, in_place(0) ? "stayed" : "moved", in_place(1) ? "stayed" : "moved");
      return 1;
    }
    usleep(20 * 1000);
  }
  printf("[notify_hold] PASS: both moved once their notifications were over\n");
  return 0;
}

#endif
