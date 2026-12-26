// Integration test: an object stays in place while halloc or hrealloc asks liballocs for its type.
//
// They do so when liballocs does not say when a library is unloaded, as this program does not; else
// the first query asks. They find the object's trailer from its raw address, and leave the type of the
// allocation site there. The site is first looked up in liballocs, which takes its own
// locks. Under liballocs every system call is trapped, and a barrier scans a thread parked in one
// from the stack pointer systrap saved (__systrap_current_saved_sp), without its registers, which
// are the trap's: a handle the runtime keeps only in a register across the lookup is not found. This
// program stands in for liballocs. In the lookup it parks as a trapped call would, while barriers run,
// its stack scanned only from halloc's or hrealloc's own frame up: the frames below, which may or may
// not save the address, are left out. The object sits above freed slots, so compaction
// would move it, and the type would go where it was. It must stay put through the lookup, and move
// once it is over, so the test cannot pass with compaction off.
#include <alaska.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#if !ALASKA_ENABLE_ANCHORAGE || !ALASKA_ENABLE_LIBALLOCS

int main(void) {
  printf("[notify_hold] ALASKA_ENABLE_ANCHORAGE or ALASKA_ENABLE_LIBALLOCS is off; skipping.\n");
  return 0;
}

#else

#include <unistd.h>
#include <unwind.h>

#define FILLERS 256
#define ALLOC_SIZE 1200
#define REALLOC_FROM 100
#define REALLOC_TO 2000
#define PARK_MS 1500
#define MOVE_DEADLINE_MS 10000
#define MASK 0x5a5a5a5a5a5a5a5aUL
#define SITE_ID 7

static __thread void *saved_sp;  // set: parked in a "trapped system call"
void *__systrap_current_saved_sp(void) { return saved_sp; }

extern unsigned long alaska_object_size(void *backing);
extern void alaska_liballocs_init(void);
extern int alaska_liballocs_held(void *backing_base);

static uintptr_t fillers[FILLERS];  // handle ^ MASK
static int armed;                   // the next lookup parks
static int asked;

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

// liballocs, as far as libalaska asks it: loaded and initialised, knowing no mapping (libalaska
// says so on stderr) but every site's file, with no lifetime policies, and one type for every site.
_Bool __liballocs_is_initialized = 1;
void __liballocs_global_init(void) {}
__thread void *volatile __current_allocsite;  // the compiler takes malloc not to read it
char __mmap_allocator[1024];
char __static_file_allocator[1024];
void *__lookup_bigalloc_from_root(const void *addr, void *a, void **out) {
  return a == __static_file_allocator ? a : NULL;
}
static _Alignas(16) char type[64];
static struct allocsite_entry {
  unsigned long allocsite_vaddr;
  void *uniqtype;
} the_entry = {0, type};
unsigned short __liballocs_allocsite_id(const void *site) { return SITE_ID; }

// The stack pointer where halloc or hrealloc called into libalaska's liballocs allocator (its file has
// its functions between these two): the frame after its last one in a backtrace has it as its CFA.
static _Unwind_Reason_Code find_sp(struct _Unwind_Context *c, void *arg) {
  void **sp = arg;
  uintptr_t f = _Unwind_GetRegionStart(c);
  if (f >= (uintptr_t)alaska_liballocs_init && f <= (uintptr_t)alaska_liballocs_held) {
    *sp = c;
  } else if (*sp) {
    *sp = (void *)_Unwind_GetCFA(c);
    return _URC_END_OF_STACK;
  }
  return _URC_NO_REASON;
}

// Looks the site up. The object is above the fillers: free them, and park while barriers run.
struct allocsite_entry *__liballocs_find_allocsite_entry_at(const void *site) {
  if (armed) {
    armed = 0;
    asked = 1;
    for (int i = 0; i < FILLERS; i++) free((void *)(fillers[i] ^ MASK));
    void *sp = NULL;
    _Unwind_Backtrace(find_sp, &sp);
    if (!sp) {
      printf("[notify_hold] FAIL: libalaska's liballocs allocator is not on the stack\n");
      exit(1);
    }
    saved_sp = sp;
    unsigned long t0 = now_ms();
    while (now_ms() - t0 < PARK_MS) usleep(10 * 1000);
    saved_sp = NULL;
  }
  return &the_entry;
}

// What libalaska writes in a trailer for that type (struct insert_with_type).
static uint64_t typed(void) { return 1 | SITE_ID << 1 | (uint64_t)((uintptr_t)type >> 3) << 16; }

static uintptr_t held[2];   // handle ^ MASK
static uintptr_t bases[2];  // address after the call

__attribute__((noinline)) static int check(const char *what, int i, uintptr_t h) {
  uintptr_t now = (uintptr_t)alaska_translate((void *)(h ^ MASK));
  uint64_t trailer = *(volatile uint64_t *)(now + alaska_object_size((void *)now) - 8);
  held[i] = h;
  bases[i] = now;
  if (!asked) {
    printf("[notify_hold] FAIL: %s: liballocs was not asked for the site\n", what);
    return 0;
  }
  asked = 0;
  if (trailer != typed()) {
    printf("[notify_hold] FAIL: %s: the object moved while liballocs was asked for its site "
           "(at %#lx, trailer %#lx, not %#lx)\n",
        what, (unsigned long)now, (unsigned long)trailer, (unsigned long)typed());
    return 0;
  }
  printf("[notify_hold] %s: in place through the lookup\n", what);
  return 1;
}

// Only halloc and hrealloc have the handle, during the call and after: a copy in main would be found.
__attribute__((noinline)) static uintptr_t make(size_t size) { return (uintptr_t)malloc(size) ^ MASK; }
__attribute__((noinline)) static uintptr_t grow(uintptr_t h) {
  return (uintptr_t)realloc((void *)(h ^ MASK), REALLOC_TO) ^ MASK;
}

__attribute__((noinline)) static int in_place(int i) {
  return (uintptr_t)alaska_translate((void *)(held[i] ^ MASK)) == bases[i];
}

int main(void) {
  int ok = 1;
  static char sites[2];

  fill(ALLOC_SIZE);
  __current_allocsite = &sites[0];
  armed = 1;
  uintptr_t a = make(ALLOC_SIZE);
  __current_allocsite = NULL;
  ok &= check("halloc", 0, a);

  uintptr_t b = make(REALLOC_FROM);
  fill(REALLOC_TO);
  scrub();
  __current_allocsite = &sites[1];
  armed = 1;
  b = grow(b);
  __current_allocsite = NULL;
  ok &= check("hrealloc", 1, b);
  if (!ok) return 1;

  // Let go of both: each must move now, or compaction was never going to move it.
  scrub();
  unsigned long t0 = now_ms();
  while (in_place(0) || in_place(1)) {
    if (now_ms() - t0 > MOVE_DEADLINE_MS) {
      printf("[notify_hold] FAIL: not moved %d s after the lookups (halloc's %s, "
             "hrealloc's %s): compaction is not running, the test proves nothing\n",
          MOVE_DEADLINE_MS / 1000, in_place(0) ? "stayed" : "moved", in_place(1) ? "stayed" : "moved");
      return 1;
    }
    usleep(20 * 1000);
  }
  printf("[notify_hold] PASS: both moved once their lookups were over\n");
  return 0;
}

#endif
