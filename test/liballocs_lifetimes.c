// Integration test: who frees an alaska object that has liballocs lifetime policies. Run under the
// liballocs preload. An object is held by alaska (for the program and the collector) and by any
// policy a client attached through liballocs: the manual one, or a GC policy it registered, as a
// language runtime does for the objects it has proxies of. It must be freed once the last of them
// lets go, and not before. One PASS/FAIL line per form; exits non-zero on any FAIL.
#include <alaska.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#if !ALASKA_ENABLE_LIBALLOCS

int main(void) {
  printf("[liballocs-lifetimes] ALASKA_ENABLE_LIBALLOCS is off; skipping.\n");
  return 0;
}

#else

#define MANUAL 0
#define MASK 0x5a5a5a5a5a5a5a5aUL
#define SMALL 48
#define HUGE (1 << 20)
#define FREED_MS 5000  // time enough to be freed
#define KEPT_MS 1000   // a few barriers, to see it is not

typedef void (*gc_callback)(const void *target, const void **from);
// The preload's.
extern int __liballocs_register_gc_policy(gc_callback addref, gc_callback delref) __attribute__((weak));
extern void __liballocs_attach_lifetime_policy(int policy, const void *obj) __attribute__((weak));
extern void __liballocs_detach_lifetime_policy(int policy, const void *obj) __attribute__((weak));
extern void *alaska_object_base(void *backing);

static int failed, client;
static void no_ref(const void *target, const void **from) {}

static void report(const char *form, int ok) {
  printf("[liballocs-lifetimes] %s %s\n", ok ? "PASS:" : "FAIL:", form);
  if (!ok) failed = 1;
}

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

// The object under test. Both hidden from the collector, which takes a handle or an address it
// finds on the stack or in a global for a reference.
static uintptr_t handle;  // ^ MASK
static uintptr_t raw;     // ^ MASK

__attribute__((noinline)) static void make(size_t size) {
  void *h = halloc(size);
  handle = (uintptr_t)h ^ MASK;
  raw = (uintptr_t)alaska_translate(h) ^ MASK;
}
__attribute__((noinline)) static void attach(int policy) {
  __liballocs_attach_lifetime_policy(policy, alaska_translate((void *)(handle ^ MASK)));
}
__attribute__((noinline)) static void detach(int policy) {
  __liballocs_detach_lifetime_policy(policy, alaska_translate((void *)(handle ^ MASK)));
}
__attribute__((noinline)) static void program_free(void) { hfree((void *)(handle ^ MASK)); }
__attribute__((noinline)) static void resize(size_t size) {
  void *h = hrealloc((void *)(handle ^ MASK), size);
  handle = (uintptr_t)h ^ MASK;
  raw = (uintptr_t)alaska_translate(h) ^ MASK;
}

// Is there no object there? Nothing is allocated while we ask, and compaction is off
// (ALASKA_NO_COMPACT, see the target): it would move it.
static int gone(void) { return alaska_object_base((void *)(raw ^ MASK)) == NULL; }
static int freed(void) {
  scrub();
  for (unsigned long t0 = now_ms(); now_ms() - t0 < FREED_MS; usleep(20 * 1000))
    if (gone()) return 1;
  return 0;
}
static int kept(void) {
  scrub();
  for (unsigned long t0 = now_ms(); now_ms() - t0 < KEPT_MS; usleep(20 * 1000))
    if (gone()) return 0;
  return 1;
}

// The program frees an object nobody else holds.
static void unheld(const char *form, size_t size) {
  make(size);
  int ok = kept();
  program_free();
  report(form, ok && freed());
}

// A client holds it past the program's free, and frees it by letting go.
static void held(const char *form, size_t size, size_t resized) {
  make(size);
  attach(client);
  if (resized) resize(resized);
  program_free();
  int ok = kept();
  detach(client);
  report(form, ok && freed());
}

// A client lets go first: the program still has it.
static void client_first(const char *form, size_t size) {
  make(size);
  attach(client);
  detach(client);
  int ok = kept();
  program_free();
  report(form, ok && freed());
}

// The manual policy, attached by a client, is a hold like any other: hfree leaves it alone.
static void manual(const char *form, size_t size) {
  make(size);
  attach(MANUAL);
  program_free();
  int ok = kept();
  detach(MANUAL);
  report(form, ok && freed());
}

#if ALASKA_ENABLE_CYCLE_COLLECTION
__attribute__((noinline)) static void ref(void) { alaska_inc_refcount((void *)(handle ^ MASK)); }
__attribute__((noinline)) static void unref(void) { alaska_dec_refcount((void *)(handle ^ MASK)); }

// Nobody frees it, its count drops to 0: the collector's.
static void collected(void) {
  make(SMALL);
  ref();
  int ok = kept();
  unref();
  report("collected", ok && freed());
}

// ... unless a policy, any, holds it.
static void collected_held(const char *form, int policy) {
  make(SMALL);
  attach(policy);
  ref();
  unref();
  int ok = kept();
  detach(policy);
  report(form, ok && freed());
}

// Freed by the program but still counted, as by a proxy: the collector's, once it is not.
static void counted(void) {
  make(SMALL);
  ref();
  program_free();
  int ok = kept();
  unref();
  report("counted", ok && freed());
}
#endif

int main(void) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (&__liballocs_register_gc_policy) client = __liballocs_register_gc_policy(no_ref, no_ref);
  if (client <= 0) {
    printf("[liballocs-lifetimes] FAIL: no gc policy (%d): not under the liballocs preload?\n", client);
    return 1;
  }
  unheld("unheld", SMALL);
  unheld("unheld huge", HUGE);
  held("held", SMALL, 0);
  held("held huge", HUGE, 0);
  held("held, resized", SMALL, 4 * SMALL);
  held("held, resized to huge", SMALL, HUGE);
  held("held huge, resized to small", HUGE, SMALL);
  client_first("client first", SMALL);
  client_first("client first, huge", HUGE);
  manual("manual", SMALL);
  manual("manual huge", HUGE);
#if ALASKA_ENABLE_CYCLE_COLLECTION
  collected();
  collected_held("collected, held", client);
  collected_held("collected, held manually", MANUAL);
  counted();
#endif
  return failed;
}

#endif
