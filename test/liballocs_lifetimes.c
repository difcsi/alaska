// Integration test: who frees an alaska object that has liballocs lifetime policies. Run under the
// liballocs preload. An object is held by its owner, liballocs' manual policy (for the program and
// the collector), and by any GC policy a client registered and attached through liballocs, as a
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
extern unsigned long alaska_object_size(void *backing);

static int failed, client, clients[3];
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
__attribute__((noinline)) static void detach_raw(int policy) {
  __liballocs_detach_lifetime_policy(policy, (void *)(raw ^ MASK));
}
// A pattern in its first SMALL bytes, with no byte that could make a word a handle.
__attribute__((noinline)) static void fill(void) {
  unsigned char *p = (unsigned char *)(handle ^ MASK);
  for (int i = 0; i < SMALL; i++) p[i] = (i * 7) & 0x7f;
}
__attribute__((noinline)) static int filled(void) {
  unsigned char *p = (unsigned char *)(raw ^ MASK);
  for (int i = 0; i < SMALL; i++)
    if (p[i] != ((i * 7) & 0x7f)) return 0;
  return 1;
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

// ... and hrealloc moves it: the program has the new one, the client the old one, as it was.
static void held_moved(const char *form, size_t size, size_t resized) {
  make(size);
  fill();
  attach(client);
  uintptr_t old = raw;
  resize(resized);
  program_free();
  int ok = freed();
  raw = old;
  ok = ok && kept() && filled();
  detach_raw(client);
  report(form, ok && freed());
}

// A huge object of a size not a multiple of 8, or resized to one: its trailer, the last 8 bytes
// of what alaska tells liballocs it has, is 8-byte aligned, as the atomics on it need, and it
// still has all it asked for.
static void huge_odd(const char *form, size_t size, size_t resized) {
  make(size);
  if (resized) resize(resized);
  void *b = (void *)(raw ^ MASK);
  int ok = ((uintptr_t)b + alaska_object_size(b)) % 8 == 0 &&
           alaska_usable_size((void *)(handle ^ MASK)) >= (resized ? resized : size);
  attach(client);
  program_free();
  ok = ok && kept();
  detach(client);
  report(form, ok && freed());
}

// ... and hrealloc to, from or between odd sizes copies its trailer where the new object's is:
// else the owner's hold is lost, and the program's free never frees it.
static void unheld_resized(const char *form, size_t size, size_t resized) {
  make(size);
  resize(resized);
  program_free();
  report(form, freed());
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

// Three clients hold it: freed by the last to let go, whatever the order.
static void held_by_three(const char *form, int first, int second, int third) {
  make(SMALL);
  attach(clients[0]); attach(clients[1]); attach(clients[2]);
  program_free();
  detach(clients[first]);
  detach(clients[second]);
  int ok = kept();
  detach(clients[third]);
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

// Freed by the program though still counted: freed, or as soon as the last client lets go.
static void counted(void) {
  make(SMALL);
  ref();
  program_free();
  report("counted", freed());
  make(SMALL);
  ref();
  attach(client);
  program_free();
  int ok = kept();
  detach(client);
  report("counted, held", ok && freed());
}

// A counted heap slot holding the object's handle, as p in p = realloc(p, n).
static uintptr_t slot;  // ^ MASK

__attribute__((noinline)) static void store(void) {
  void **s = hcalloc(1, SMALL);
  s[0] = (void *)(handle ^ MASK);
  slot = (uintptr_t)s ^ MASK;
}
__attribute__((noinline)) static void resize_stored(size_t size) {
  void **s = (void **)(slot ^ MASK);
  s[0] = hrealloc(s[0], size);
}
__attribute__((noinline)) static void free_stored(void) {
  void **s = (void **)(slot ^ MASK);
  hfree(s[0]);
  hfree(s);
}

// Held, and moved out of a counted slot: freed once the client lets go.
static void held_moved_stored(void) {
  make(SMALL);
  attach(client);
  store();
  resize_stored(HUGE);
  int ok = kept();
  detach_raw(client);
  ok = ok && freed();
  free_stored();
  report("held, resized to huge, stored", ok);
}

// Two cycles of two objects, each holding the other's handle.
static uintptr_t cycles[4];  // raw ^ MASK

__attribute__((noinline)) static void make_cycle(int i, int policy) {
  void **a = hcalloc(1, SMALL), **b = hcalloc(1, SMALL);
  a[0] = b;
  b[0] = a;
  if (policy) __liballocs_attach_lifetime_policy(policy, alaska_translate(a));
  alaska_inc_refcount(a); alaska_dec_refcount(a);
  alaska_inc_refcount(b); alaska_dec_refcount(b);
  cycles[i] = (uintptr_t)alaska_translate(a) ^ MASK;
  cycles[i + 1] = (uintptr_t)alaska_translate(b) ^ MASK;
  handle = (uintptr_t)a ^ MASK;
}
static int cycle_gone(int i) {
  return alaska_object_base((void *)(cycles[i] ^ MASK)) == NULL &&
         alaska_object_base((void *)(cycles[i + 1] ^ MASK)) == NULL;
}
static int cycle_there(int i) {
  return alaska_object_base((void *)(cycles[i] ^ MASK)) != NULL &&
         alaska_object_base((void *)(cycles[i + 1] ^ MASK)) != NULL;
}
static int cycle_freed(int i) {
  scrub();
  for (unsigned long t0 = now_ms(); now_ms() - t0 < FREED_MS; usleep(20 * 1000))
    if (alaska_collect_cycles(), cycle_gone(i)) return 1;
  return 0;
}

// A client holds a member of one: the collector frees the other, and the held one once it lets go.
static void cycle_held(void) {
  make_cycle(2, 0);
  make_cycle(0, client);
  int ok = cycle_freed(2);
  for (unsigned long t0 = now_ms(); now_ms() - t0 < KEPT_MS; usleep(20 * 1000))
    if (alaska_collect_cycles(), !cycle_there(0)) ok = 0;
  detach(client);
  report("cycle, held", ok && cycle_freed(0));
}
#endif

int main(void) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  for (int i = 0; i < 3; i++) {
    if (&__liballocs_register_gc_policy) clients[i] = __liballocs_register_gc_policy(no_ref, no_ref);
    if (clients[i] <= 0) {
      printf("[liballocs-lifetimes] FAIL: no gc policy (%d): not under the liballocs preload?\n", clients[i]);
      return 1;
    }
  }
  client = clients[0];
  unheld("unheld", SMALL);
  unheld("unheld huge", HUGE);
  held("held", SMALL, 0);
  held("held huge", HUGE, 0);
  held("held, resized", SMALL, 4 * SMALL);
  held_moved("held, resized to huge", SMALL, HUGE);
  held_moved("held huge, resized to small", HUGE, SMALL);
  huge_odd("held huge, odd size", HUGE + 1, 0);
  huge_odd("held, resized to huge, odd size", SMALL, HUGE + 3);
  huge_odd("held huge, resized to odd size", HUGE, HUGE + 5);
  unheld_resized("unheld, resized to huge, odd size", SMALL, HUGE + 3);
  unheld_resized("unheld huge, odd size, resized to odd size", HUGE + 1, HUGE + 5);
  unheld_resized("unheld huge, odd size, resized to small", HUGE + 1, SMALL);
  client_first("client first", SMALL);
  client_first("client first, huge", HUGE);
  held_by_three("held by three", 0, 1, 2);
  held_by_three("held by three, reversed", 2, 1, 0);
#if ALASKA_ENABLE_CYCLE_COLLECTION
  collected();
  collected_held("collected, held", client);
  counted();
  held_moved_stored();
  cycle_held();
#endif
  return failed;
}

#endif
