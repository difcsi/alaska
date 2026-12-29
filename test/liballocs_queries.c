// Integration test: libalaska's liballocs allocator. Built through the alaska driver and
// liballocs' allocscc, so its allocation sites are typed, and run under the liballocs preload
// (test/liballocs_queries.sh). liballocs is asked about alaska objects: each must be alaska's,
// with its base, the exact size asked for and the type of its allocation site, also once
// compaction moved it and after hrealloc, for 70000 live objects, for a huge object and for one
// allocated in a constructor of a DT_NEEDED library. A type set through liballocs must be the
// object's from then on, with its lifetime policies as they were, for an untyped, a typed and a
// huge object, also while another thread attaches and detaches a policy. A freed huge object's
// mapping must be gone from liballocs, an object from a site allocscc never saw has no type, and
// allocations racing forced collections must never make the barrier call liballocs (libalaska
// aborts if it would), and a policy a keeper attaches or detaches while the program hreallocs the
// object, once hrealloc has pointed the handle at the new data, must stay as the keeper left it.
// One PASS/FAIL line per form; exits non-zero on any FAIL.
//
// The same file builds the two helper libraries: -DLQ_UNTYPED one compiled without allocscc,
// whose sites liballocs does not know, and -DLQ_CTOR one compiled with it that allocates from a
// constructor. Code alaska compiled passes another module the object, not the handle, so the
// helpers take a handle where it is stored.
#include <alaska.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct node {
  struct node *next;
  long v;
};

struct other {
  long a, b, c;
};

#if defined(LQ_UNTYPED)

void *lq_untyped_alloc(size_t n) { return halloc(n); }
void lq_untyped_realloc(void **slot, size_t n) { *slot = hrealloc(*slot, n); }

#elif defined(LQ_CTOR)

static struct node *ctor_node;
__attribute__((constructor)) static void lq_ctor(void) { ctor_node = halloc(sizeof *ctor_node); }
void *lq_ctor_node(void) { return ctor_node; }

#else

#include <errno.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

struct allocator;
struct uniqtype;
struct liballocs_err;
extern struct liballocs_err *__liballocs_get_alloc_info(const void *obj, struct allocator **out_allocator,
    const void **out_alloc_start, unsigned long *out_alloc_size_bytes, struct uniqtype **out_alloc_uniqtype,
    const void **out_alloc_site);
extern const char *__liballocs_uniqtype_name(const struct uniqtype *u);
extern void __liballocs_set_alloc_type(void *obj, const struct uniqtype *type) __attribute__((weak));
typedef void (*gc_callback)(const void *target, const void **from);
extern int __liballocs_register_gc_policy(gc_callback addref, gc_callback delref) __attribute__((weak));
extern void __liballocs_attach_lifetime_policy(int policy, const void *obj) __attribute__((weak));
extern void __liballocs_detach_lifetime_policy(int policy, const void *obj) __attribute__((weak));
extern unsigned long alaska_object_size(void *backing);

extern void *lq_untyped_alloc(size_t n);
extern void lq_untyped_realloc(void **slot, size_t n);
extern void *lq_ctor_node(void);

#define MANY 70000
#define FILLERS 256
#define HUGE_NODES 65536 /* 1 MiB */
#define SITES 200
#define COLLECTIONS 20

static int failed;

static void report(const char *form, int ok, const char *why) {
  printf("[liballocs-queries] %s %s%s%s\n", ok ? "PASS:" : "FAIL:", form, ok ? "" : ": ", ok ? "" : why);
  if (!ok) failed = 1;
}

// What liballocs says about the object at raw address `raw`.
struct info {
  const char *allocator;
  const void *base;
  unsigned long size;
  const char *type;  // NULL for no type
};

static struct info query(const void *raw) {
  struct allocator *a = NULL;
  const void *base = NULL;
  unsigned long size = 0;
  struct uniqtype *t = NULL;
  __liballocs_get_alloc_info(raw, &a, &base, &size, &t, NULL);
  // struct allocator starts with its name.
  struct info i = {a ? *(const char *const *)a : "(none)", base, size, t ? __liballocs_uniqtype_name(t) : NULL};
  return i;
}

// liballocs types an allocation from malloc(sizeof (struct node)) as an array of them,
// __ARR_node.
static int type_is(const char *got, const char *want) {
  if (!want || !got) return got == want;
  if (strncmp(got, "__ARR_", 6) == 0) got += 6;
  return strcmp(got, want) == 0;
}

// Is `h`'s object alaska's, based at its backing, `size` bytes long and of type `type` (NULL:
// none)? Says what liballocs said otherwise.
static __thread char why[512];
static int is(void *h, unsigned long size, const char *type) {
  void *raw = alaska_translate(h);
  struct info i = query(raw);
  int ok = strcmp(i.allocator, "alaska") == 0 && i.base == raw && i.size == size && type_is(i.type, type);
  if (!ok)
    snprintf(why, sizeof why, "%p: allocator %s, base %p, size %lu, type %s (want alaska, %p, %lu, %s)", raw,
        i.allocator, i.base, i.size, i.type ? i.type : "(none)", raw, size, type ? type : "(none)");
  return ok;
}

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

static unsigned long now_ms(void) { return alaska_timestamp() / 1000000UL; }

__attribute__((noinline)) static void typed(void) {
  struct node *n = halloc(sizeof *n);
  report("typed", is(n, sizeof *n, "node"), why);
}

static struct node *many_nodes[MANY];
__attribute__((noinline)) static void many(void) {
  for (int i = 0; i < MANY; i++) many_nodes[i] = halloc(sizeof(struct node));
  int ok = 1;
  for (int i = 0; i < MANY && ok; i++) ok = is(many_nodes[i], sizeof(struct node), "node");
  report("many", ok, why);
  for (int i = 0; i < MANY; i++) many_nodes[i] = NULL;
}

// Compaction moves an object down over freed slots below it. `moved_node` is in a global, which
// keeps it alive without pinning it, as a stack would.
static struct node *moved_node;
static struct node *fillers[FILLERS];
static uintptr_t moved_from;
__attribute__((noinline)) static void moved_setup(void) {
  for (int i = 0; i < FILLERS; i++) fillers[i] = halloc(sizeof(struct node));
  moved_node = halloc(sizeof(struct node));
  moved_from = (uintptr_t)alaska_translate(moved_node);
  for (int i = 0; i < FILLERS; i++) {
    alaska_hfree_now(fillers[i]);
    fillers[i] = NULL;
  }
}
__attribute__((noinline)) static int moved_yet(void) {
  return (uintptr_t)alaska_translate(moved_node) != moved_from;
}
__attribute__((noinline)) static void moved(void) {
  moved_setup();
  scrub();
  unsigned long t0 = now_ms();
  while (!moved_yet() && now_ms() - t0 < 10000) usleep(20 * 1000);
  if (!moved_yet()) {
    report("moved", 0, "not moved by compaction within 10 s");
    return;
  }
  report("moved", is(moved_node, sizeof(struct node), "node"), why);
}

static void *realloc_slot;
__attribute__((noinline)) static void realloc_type(void) {
  struct node *n = halloc(sizeof *n);
  realloc_slot = n;
  lq_untyped_realloc(&realloc_slot, 2 * sizeof(struct node));
  void *m = realloc_slot;
  int ok = is(m, 2 * sizeof(struct node), NULL);  // the realloc's type, as with liballocs' malloc
  if (!ok) {
    char w[600];
    snprintf(w, sizeof w, "untyped realloc: %s", why);
    report("realloc_type", 0, w);
    return;
  }
  struct other *o = hrealloc(m, sizeof(struct other));
  ok = is(o, sizeof *o, "other");
  if (!ok) {
    char w[600];
    snprintf(w, sizeof w, "typed realloc: %s", why);
    report("realloc_type", 0, w);
    return;
  }
  report("realloc_type", 1, "");
}

__attribute__((noinline)) static void exact_size(void) {
  void *a = halloc(1), *b = halloc(17), *c = halloc(0);
  void *raws[3] = {alaska_translate(a), alaska_translate(b), alaska_translate(c)};
  unsigned long want[3] = {1, 17, 0};
  int ok = 1;
  for (int i = 0; i < 3 && ok; i++) {
    struct info in = query(raws[i]);
    ok = strcmp(in.allocator, "alaska") == 0 && in.base == raws[i] && in.size == want[i];
    if (!ok)
      snprintf(why, sizeof why, "halloc(%lu): allocator %s, base %p, size %lu (want alaska, %p)", want[i],
          in.allocator, in.base, in.size, raws[i]);
  }
  report("exact_size", ok, why);
}

__attribute__((noinline)) static void huge(void) {
  struct node *h = halloc(HUGE_NODES * sizeof(struct node));
  report("huge", is(h, HUGE_NODES * sizeof(struct node), "node"), why);
  // Freed, its mapping is the kernel's to give again; something mapped there next is not
  // alaska's. The address may be taken by the time we map it: try again with another.
  for (int tries = 0; tries < 5; tries++) {
    if (tries) h = halloc(HUGE_NODES * sizeof(struct node));
    void *page = (void *)((uintptr_t)alaska_translate(h) & ~(uintptr_t)4095);
    hfree(h);
    void *m = mmap(page, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (m == MAP_FAILED || m != page) {
      if (m != MAP_FAILED) munmap(m, 4096);
      continue;
    }
    struct info i = query((char *)m + 64);
    int ok = strcmp(i.allocator, "alaska") != 0;
    if (!ok) snprintf(why, sizeof why, "%p, mapped over a freed huge object, is still alaska's", m);
    report("huge_reuse", ok, why);
    munmap(m, 4096);
    return;
  }
  report("huge_reuse", 0, "could not map over a freed huge object's address in 5 tries");
}

// The lifetime-policy bits of the trailer of `h`'s object.
static unsigned policies(void *h) {
  unsigned long w;
  memcpy(&w, (char *)h + alaska_object_size(alaska_translate(h)) - sizeof w, sizeof w);
  return w >> 60;
}

static void no_ref(const void *target, const void **from) {}

// One thread attaches and detaches a policy, and checks the bits after each, while another
// retypes the object until it is done.
#define RACE_ROUNDS 100000
static void *race_h;
static int race_policy;
static volatile int race_done;
static char race_why[256];
static void *toggle_policy(void *arg) {
  unsigned base = policies(race_h), bit = 1u << race_policy;
  for (int i = 0; i < RACE_ROUNDS && !race_why[0]; i++) {
    __liballocs_attach_lifetime_policy(race_policy, race_h);
    unsigned p = policies(race_h);
    if (p != (base | bit))
      snprintf(race_why, sizeof race_why, "round %d: attached, policies %#x, want %#x", i, p, base | bit);
    __liballocs_detach_lifetime_policy(race_policy, race_h);
    p = policies(race_h);
    if (!race_why[0] && p != base)
      snprintf(race_why, sizeof race_why, "round %d: detached, policies %#x, want %#x", i, p, base);
  }
  race_done = 1;
  return NULL;
}

// A client sets an object's type, as a language runtime does for each object it constructs, with
// a policy of its own attached.
__attribute__((noinline)) static void set_type(void) {
  if (!&__liballocs_set_alloc_type) {
    report("set_type", 0, "no __liballocs_set_alloc_type: not under the liballocs preload?");
    return;
  }
  struct other *proto = halloc(sizeof *proto);
  struct uniqtype *t = NULL;
  __liballocs_get_alloc_info(alaska_translate(proto), NULL, NULL, NULL, &t, NULL);
  int policy = &__liballocs_register_gc_policy ? __liballocs_register_gc_policy(no_ref, no_ref) : -1;
  struct {
    const char *form;
    void *h;
    unsigned long size;
  } cases[] = {
      {"set_type_untyped", lq_untyped_alloc(48), 48},
      {"set_type_typed", halloc(sizeof(struct node)), sizeof(struct node)},
      {"set_type_huge", halloc(HUGE_NODES * sizeof(struct node)), HUGE_NODES * sizeof(struct node)},
  };
  for (int i = 0; i < 3; i++) {
    void *h = cases[i].h;
    if (policy > 0) __liballocs_attach_lifetime_policy(policy, h);
    unsigned before = policies(h);
    __liballocs_set_alloc_type(h, t);
    int ok = t && is(h, cases[i].size, "other");
    unsigned after = policies(h);
    if (ok && after != before) {
      ok = 0;
      snprintf(why, sizeof why, "lifetime policies %#x, were %#x", after, before);
    }
    report(cases[i].form, ok, t ? why : "no type for a struct other");
    if (policy > 0) __liballocs_detach_lifetime_policy(policy, h);
  }
  if (policy <= 0 || !t) {
    report("set_type_racing", 0, t ? "no lifetime policy could be registered" : "no type for a struct other");
    return;
  }
  struct node *n = halloc(sizeof *n);
  race_h = n;
  race_policy = policy;
  struct uniqtype *node_t = NULL;
  __liballocs_get_alloc_info(n, NULL, NULL, NULL, &node_t, NULL);
  pthread_t th;
  pthread_create(&th, NULL, toggle_policy, NULL);
  for (int i = 0; !race_done; i++) __liballocs_set_alloc_type(n, (i & 1) ? t : node_t);
  pthread_join(th, NULL);
  __liballocs_set_alloc_type(n, t);
  int ok = !race_why[0] && is(n, sizeof *n, "other");
  report("set_type_racing", ok, race_why[0] ? race_why : why);
}

__attribute__((noinline)) static void untyped(void) {
  void *u = lq_untyped_alloc(24);
  report("untyped", is(u, 24, NULL), why);
}

__attribute__((noinline)) static void ctor_alloc(void) {
  report("ctor_alloc", is(lq_ctor_node(), sizeof(struct node), "node"), why);
}

// SITES distinct allocation sites, one per function.
static struct node *site_objs[2][SITES];
static __thread int site_thread;
#define SITE(n) \
  __attribute__((noinline)) static void site_##n(void) { site_objs[site_thread][n] = halloc(sizeof(struct node)); }
#define SITES10(t) SITE(t##0) SITE(t##1) SITE(t##2) SITE(t##3) SITE(t##4) SITE(t##5) SITE(t##6) SITE(t##7) SITE(t##8) SITE(t##9)
SITE(0) SITE(1) SITE(2) SITE(3) SITE(4) SITE(5) SITE(6) SITE(7) SITE(8) SITE(9)
SITES10(1) SITES10(2) SITES10(3) SITES10(4) SITES10(5) SITES10(6) SITES10(7) SITES10(8) SITES10(9)
SITES10(10) SITES10(11) SITES10(12) SITES10(13) SITES10(14) SITES10(15) SITES10(16) SITES10(17) SITES10(18) SITES10(19)
#define FN(n) site_##n,
#define FNS10(t) FN(t##0) FN(t##1) FN(t##2) FN(t##3) FN(t##4) FN(t##5) FN(t##6) FN(t##7) FN(t##8) FN(t##9)
static void (*const site_fns[SITES])(void) = {FN(0) FN(1) FN(2) FN(3) FN(4) FN(5) FN(6) FN(7) FN(8) FN(9)
    FNS10(1) FNS10(2) FNS10(3) FNS10(4) FNS10(5) FNS10(6) FNS10(7) FNS10(8) FNS10(9)
    FNS10(10) FNS10(11) FNS10(12) FNS10(13) FNS10(14) FNS10(15) FNS10(16) FNS10(17) FNS10(18) FNS10(19)};

static volatile int collecting;
static int site_ok[2];
static char site_why[2][512];
static void *site_worker(void *arg) {
  site_thread = (int)(intptr_t)arg;
  int ok = 1;
  // Every site at least once, and on while the collections run.
  for (int round = 0; round == 0 || collecting; round++)
    for (int s = 0; s < SITES; s++) site_fns[s]();
  for (int s = 0; s < SITES && ok; s++) ok = is(site_objs[site_thread][s], sizeof(struct node), "node");
  site_ok[site_thread] = ok;
  if (!ok) strcpy(site_why[site_thread], why);
  return NULL;
}
__attribute__((noinline)) static void barrier_no_liballocs(void) {
  pthread_t t[2];
  collecting = 1;
  for (int i = 0; i < 2; i++) pthread_create(&t[i], NULL, site_worker, (void *)(intptr_t)i);
  for (int i = 0; i < COLLECTIONS; i++) alaska_collect_cycles();
  collecting = 0;
  for (int i = 0; i < 2; i++) pthread_join(t[i], NULL);
  report("barrier_no_liballocs", site_ok[0] && site_ok[1], site_ok[0] ? site_why[1] : site_why[0]);
}

// A keeper attaches or detaches a policy as soon as hrealloc has pointed the object's handle at
// its new data, while hrealloc still runs; hrealloc's write of the trailer must not undo it. The
// keeper takes no address but the one the handle names, and none of an object hrealloc frees:
// the program waits for it before each hrealloc.
#define KEEPER_MS 2000
static void keeper_ref(const void *target, const void **from) {}
static struct node *keeper_obj;
static unsigned long keeper_ready, keeper_returned;  // rounds the keeper is ready for, hreallocs returned
static int keeper_done, keeper_policy;
static unsigned long keeper_checked, keeper_lost;
static int has_policy(void *raw) {
  unsigned long *w = (unsigned long *)((char *)raw + alaska_object_size(raw) - 8);
  return (__atomic_load_n(w, __ATOMIC_ACQUIRE) >> (60 + keeper_policy)) & 1;
}
static void *keeper(void *arg) {
  for (unsigned long i = 0, t0 = now_ms(); now_ms() - t0 < KEEPER_MS; i++) {
    // Every other round the policy is on before, and the keeper detaches it.
    int detach = i & 1;
    void *old = alaska_translate(keeper_obj), *raw;
    if (detach) __liballocs_attach_lifetime_policy(keeper_policy, old);
    __atomic_store_n(&keeper_ready, i + 1, __ATOMIC_RELEASE);
    while ((raw = alaska_translate(keeper_obj)) == old && __atomic_load_n(&keeper_returned, __ATOMIC_ACQUIRE) <= i)
      continue;
    raw = alaska_translate(keeper_obj);
    if (detach) __liballocs_detach_lifetime_policy(keeper_policy, raw);
    else __liballocs_attach_lifetime_policy(keeper_policy, raw);
    while (__atomic_load_n(&keeper_returned, __ATOMIC_ACQUIRE) <= i) continue;
    keeper_checked++;
    if (has_policy(raw) == detach) keeper_lost++;
    if (!detach) __liballocs_detach_lifetime_policy(keeper_policy, raw);
  }
  __atomic_store_n(&keeper_done, 1, __ATOMIC_RELEASE);
  return NULL;
}
__attribute__((noinline)) static void realloc_racing(void) {
  keeper_policy = &__liballocs_register_gc_policy ? __liballocs_register_gc_policy(keeper_ref, keeper_ref) : -1;
  if (keeper_policy <= 0) {
    report("realloc_racing", 0, "no gc policy: not under the liballocs preload?");
    return;
  }
  keeper_obj = halloc(sizeof(struct node));
  pthread_t t;
  pthread_create(&t, NULL, keeper, NULL);
  int same = 1;
  for (unsigned long i = 0;; i++) {
    while (__atomic_load_n(&keeper_ready, __ATOMIC_ACQUIRE) <= i && !__atomic_load_n(&keeper_done, __ATOMIC_ACQUIRE))
      continue;
    if (__atomic_load_n(&keeper_done, __ATOMIC_ACQUIRE)) break;
    struct node *n = hrealloc(keeper_obj, (i & 1 ? 1 : 4) * sizeof(struct node));
    same = same && n == keeper_obj;
    __atomic_store_n(&keeper_returned, i + 1, __ATOMIC_RELEASE);
  }
  pthread_join(t, NULL);
  char w[128];
  snprintf(w, sizeof w, "the keeper's policy lost or kept against it %lu times in %lu%s", keeper_lost, keeper_checked,
      same ? "" : ", and hrealloc changed the handle");
  report("realloc_racing", same && keeper_checked && !keeper_lost, w);
}

int main(void) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  typed();
  many();
  moved();
  realloc_type();
  exact_size();
  huge();
  untyped();
  set_type();
  barrier_no_liballocs();
  ctor_alloc();
  realloc_racing();
  return failed;
}

#endif
