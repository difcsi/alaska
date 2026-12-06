// Integration test: a thread that libalaska's pthread_create did not make takes part in barriers.
//
// A thread joins the barrier's registry only through libalaska's pthread_create wrapper. One made
// before libalaska was loaded (it can come by dlopen), one whose pthread_create bound to libc's
// (Python's, when Python dlopens the runtime), one made by clone: no barrier used to stop or scan
// it, so the GC freed what only it held and compaction moved what it was using. Every thread here
// is made by libc's own pthread_create, found with dlsym, as such a library's would be.
//
//   untracked_threads hold    a libc thread holds the only reference to a zero-refcount object
//                             (its handle, on its stack) across barriers: it is not reclaimed;
//                             once let go, it is.
//   untracked_threads blocks  a libc thread blocks SIGUSR2: the barriers do no GC while it does,
//                             and say so once, naming it; once it unblocks, the GC runs again.
//   untracked_threads churn   1000 libc threads come and go across barriers: the barrier's
//                             table of them does not grow, and later barriers succeed.
//   untracked_threads moment  a libc thread and an alaska thread block SIGUSR2 for 20ms at a
//                             time: they are waited for, not taken for threads that never stop.
//
// Handles are kept in globals XORed with MASK, which do not look like one, so that the main
// thread's stack and the scanned globals do not hold them. Self-checking: exits non-zero
// on failure.

#define _GNU_SOURCE
#include <alaska.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define MASK 0x5a5a5a5a5a5a5a5aUL
#define POLL_MS 20
// A holder sleeps this long between uses: a barrier must stop it in libc, not at a safepoint of
// its compiled code, which the barrier patches to trap into its handler on any thread.
#define SLEEP_MS 50
#define DEADLINE_MS 10000

static unsigned long now_ms(void) { return alaska_timestamp() / 1000000UL; }
static void sleep_ms(long ms) { usleep(ms * 1000); }

// libc's pthread_create, not libalaska's.
static pthread_t libc_thread(void *(*fn)(void *), void *arg) {
  typedef int (*create_t)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
  static create_t create;
  if (!create) {
    void *libc = dlopen("libc.so.6", RTLD_NOW | RTLD_NOLOAD);
    if (libc) create = (create_t)dlsym(libc, "pthread_create");
  }
  pthread_t t;
  if (!create || create(&t, NULL, fn, arg) != 0) {
    fprintf(stderr, "[untracked] FAIL: libc's pthread_create failed\n");
    exit(1);
  }
  return t;
}

// Overwrite the stack below the caller and the scratch registers, so no dead copy of a handle is
// left where the barrier's conservative scan would find it.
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

// stderr into a file from here on, so a test can read what the runtime said.
static int g_saved_stderr = -1;
static char g_err_path[256];

static void capture_stderr(void) {
  const char *dir = getenv("TMPDIR");
  snprintf(g_err_path, sizeof(g_err_path), "%s/untracked_XXXXXX", dir && *dir ? dir : "/tmp");
  int fd = mkstemp(g_err_path);
  if (fd < 0) {
    perror("[untracked] mkstemp");
    exit(1);
  }
  fflush(stderr);
  g_saved_stderr = dup(2);
  dup2(fd, 2);
  close(fd);
}

// stderr back, what it said echoed to it. Returns how many times `needle` was said.
static int captured_count(const char *needle, char *out, size_t size) {
  fflush(stderr);
  dup2(g_saved_stderr, 2);
  int fd = open(g_err_path, O_RDONLY);
  ssize_t n = fd < 0 ? 0 : read(fd, out, size - 1);
  if (fd >= 0) close(fd);
  unlink(g_err_path);
  out[n > 0 ? n : 0] = '\0';
  fputs(out, stderr);
  int count = 0;
  for (const char *p = out; (p = strstr(p, needle)); p++) count++;
  return count;
}

#if ALASKA_ENABLE_CYCLE_COLLECTION

// Is the handle kept as `masked` still a zero-refcount handle, i.e. not reclaimed? The snapshot
// goes to memory the barrier does not scan, as words: a store over a pointer there would drop a
// reference the snapshot never took.
static uintptr_t *g_snap;
#define SNAP_CAP (1 << 20)

__attribute__((noinline)) static int in_nullcount(uintptr_t masked) {
  if (!g_snap) g_snap = mmap(NULL, SNAP_CAP * sizeof(uintptr_t), PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  size_t n = alaska_nullcount_snapshot((void **)g_snap, SNAP_CAP);
  if (n > SNAP_CAP) n = SNAP_CAP;
  int found = 0;
  for (size_t i = 0; i < n; i++) {
    if ((g_snap[i] ^ MASK) == masked) found = 1;
    g_snap[i] = 0;
  }
  return found;
}

// Zero-refcount handles no one holds, in a frame of their own: the GC's to reclaim.
#define GARBAGE 256
__attribute__((noinline)) static void make_garbage(void) {
  for (int i = 0; i < GARBAGE; i++) {
    void *obj = halloc(64);
    alaska_inc_refcount(obj);
    alaska_dec_refcount(obj);
  }
}

// Wait for the zero-refcount set to drain to `baseline`. Returns whether it did.
static int drained(int baseline) {
  unsigned long start = now_ms();
  while (alaska_nullcount_map_size() > baseline && now_ms() - start < DEADLINE_MS)
    sleep_ms(POLL_MS);
  return alaska_nullcount_map_size() <= baseline;
}

// --- hold ----------------------------------------------------------------------------------------

#define HOLD_MS 1500
#define OBJ_WORDS 8
static uintptr_t g_target;  // the handle ^ MASK
static volatile int g_holding, g_release, g_released, g_finish;
static volatile long g_bad;

// The handle lives in this frame only (a register or a slot), across every barrier of the loop.
__attribute__((noinline)) static void hold_handle(void) {
  long *h = (long *)halloc(OBJ_WORDS * sizeof(long));
  for (int i = 0; i < OBJ_WORDS; i++) h[i] = i * 7 + 3;
  alaska_inc_refcount(h);
  alaska_dec_refcount(h);
  g_target = (uintptr_t)h ^ MASK;
  g_holding = 1;
  long bad = 0;
  while (!g_release) {
    for (int i = 0; i < OBJ_WORDS; i++)
      if (h[i] != i * 7 + 3) bad++;
    sleep_ms(SLEEP_MS);
  }
  g_bad = bad;
}

static void *handle_holder(void *arg) {
  (void)arg;
  hold_handle();
  scrub();
  g_released = 1;
  while (!g_finish) sleep_ms(1);
  return NULL;
}

static int test_hold(void) {
  pthread_t t = libc_thread(handle_holder, NULL);
  while (!g_holding) sleep_ms(1);
  // The holder holds it now. Had a barrier reclaimed it before, it would not be in the set.
  int rc = 0;
  unsigned long start = now_ms();
  int kept = 1;
  while (kept && now_ms() - start < HOLD_MS) {
    sleep_ms(POLL_MS);
    kept = in_nullcount(g_target);
  }
  scrub();
  g_release = 1;
  while (!g_released) sleep_ms(1);
  if (!kept) {
    fprintf(stderr, "[untracked hold] FAIL: the object was reclaimed while a libc thread held its "
                    "handle on its stack\n");
    rc = 1;
  }
  if (g_bad) {
    fprintf(stderr, "[untracked hold] FAIL: %ld word(s) read through the handle were wrong\n",
            (long)g_bad);
    rc = 1;
  }
  // Let go: the GC must reclaim it now, so this cannot pass by the GC not running at all.
  start = now_ms();
  while (kept && now_ms() - start < DEADLINE_MS) {
    sleep_ms(POLL_MS);
    kept = in_nullcount(g_target);
    scrub();
  }
  if (kept) {
    fprintf(stderr, "[untracked hold] FAIL: the object was not reclaimed within %dms of being let "
                    "go\n", DEADLINE_MS);
    rc = 1;
  }
  g_finish = 1;
  pthread_join(t, NULL);
  if (rc == 0) printf("[untracked hold] PASS\n");
  return rc;
}

// --- blocks --------------------------------------------------------------------------------------

static volatile int g_blocking;
static int g_unblock[2], g_end[2];  // pipes: the blocker waits in read(), in libc, at no safepoint

static void *blocker(void *arg) {
  (void)arg;
  pthread_setname_np(pthread_self(), "blocks-usr2");
  sigset_t s;
  sigemptyset(&s);
  sigaddset(&s, SIGUSR2);
  pthread_sigmask(SIG_BLOCK, &s, NULL);
  g_blocking = 1;
  char c;
  while (read(g_unblock[0], &c, 1) < 0) {
  }
  pthread_sigmask(SIG_UNBLOCK, &s, NULL);
  while (read(g_end[0], &c, 1) < 0) {
  }
  return NULL;
}

static int test_blocks(void) {
  capture_stderr();
  if (pipe(g_unblock) != 0 || pipe(g_end) != 0) return 1;
  pthread_t t = libc_thread(blocker, NULL);
  while (!g_blocking) sleep_ms(1);
  int baseline = alaska_nullcount_map_size();
  make_garbage();
  scrub();
  sleep_ms(HOLD_MS);
  int left = alaska_nullcount_map_size() - baseline;
  (void)!write(g_unblock[1], "u", 1);
  int recovered = drained(baseline);
  (void)!write(g_end[1], "e", 1);
  pthread_join(t, NULL);

  static char err[1 << 16];
  int named = captured_count("(blocks-usr2) did not stop", err, sizeof(err));
  int rc = 0;
  if (left < GARBAGE) {
    fprintf(stderr, "[untracked blocks] FAIL: the GC reclaimed %d object(s) while a thread that "
                    "blocks SIGUSR2 was not stopped\n", GARBAGE - left);
    rc = 1;
  }
  if (named != 1) {
    fprintf(stderr, "[untracked blocks] FAIL: the thread was named %d times, not once\n", named);
    rc = 1;
  }
  if (!recovered) {
    fprintf(stderr, "[untracked blocks] FAIL: the GC did not run again once the thread unblocked "
                    "SIGUSR2\n");
    rc = 1;
  }
  if (rc == 0) printf("[untracked blocks] PASS\n");
  return rc;
}

// --- churn ---------------------------------------------------------------------------------------

#define CHURN 1000
// The barrier's table of threads it found unregistered (barrier.cpp). Weak: without it the test
// fails, not the link.
extern size_t alaska_barrier_untracked_slots(void) __attribute__((weak));

static void *short_lived(void *arg) {
  void *obj = halloc(64);
  alaska_inc_refcount(obj);
  alaska_dec_refcount(obj);
  usleep(500);
  if ((uintptr_t)arg & 1) pthread_exit(NULL);
  return NULL;
}

static int test_churn(void) {
  capture_stderr();
  if (!alaska_barrier_untracked_slots) {
    static char err[1 << 16];
    captured_count("did not stop", err, sizeof(err));
    fprintf(stderr, "[untracked churn] FAIL: the barrier keeps no table of unregistered threads\n");
    return 1;
  }
  size_t before = alaska_barrier_untracked_slots();
  int baseline = alaska_nullcount_map_size();
  for (long i = 0; i < CHURN; i++) pthread_join(libc_thread(short_lived, (void *)i), NULL);
  scrub();
  // Every one is gone: the next barriers let go of their slots, and succeed.
  make_garbage();
  scrub();
  int ok = drained(baseline);
  size_t after = alaska_barrier_untracked_slots();

  static char err[1 << 16];
  int stuck = captured_count("did not stop", err, sizeof(err));
  int rc = 0;
  if (after > before + 4) {
    fprintf(stderr, "[untracked churn] FAIL: the table grew from %zu to %zu slots\n", before, after);
    rc = 1;
  }
  if (!ok) {
    fprintf(stderr, "[untracked churn] FAIL: the GC did not run after the threads were gone\n");
    rc = 1;
  }
  if (stuck) {
    fprintf(stderr, "[untracked churn] FAIL: a barrier said a thread did not stop\n");
    rc = 1;
  }
  if (rc == 0) printf("[untracked churn] PASS: %zu slot(s) before, %zu after\n", before, after);
  return rc;
}

// --- moment --------------------------------------------------------------------------------------

static volatile int g_stop_flicker;

static void *flicker(void *arg) {
  (void)arg;
  sigset_t s;
  sigemptyset(&s);
  sigaddset(&s, SIGUSR2);
  while (!g_stop_flicker) {
    pthread_sigmask(SIG_BLOCK, &s, NULL);
    sleep_ms(20);
    pthread_sigmask(SIG_UNBLOCK, &s, NULL);
    sleep_ms(2);
  }
  return NULL;
}

static int test_moment(void) {
  capture_stderr();
  pthread_t a = libc_thread(flicker, NULL), b;
  pthread_create(&b, NULL, flicker, NULL);  // alaska's
  int baseline = alaska_nullcount_map_size();
  make_garbage();
  scrub();
  int ok = drained(baseline);
  sleep_ms(HOLD_MS);  // more barriers, all while they flicker
  g_stop_flicker = 1;
  pthread_join(a, NULL);
  pthread_join(b, NULL);

  static char err[1 << 16];
  int stuck = captured_count("did not stop", err, sizeof(err));
  int rc = 0;
  if (!ok) {
    fprintf(stderr, "[untracked moment] FAIL: the GC did not run while threads blocked SIGUSR2 "
                    "for 20ms at a time\n");
    rc = 1;
  }
  if (stuck) {
    fprintf(stderr, "[untracked moment] FAIL: a thread that blocks SIGUSR2 for a moment was said "
                    "not to stop\n");
    rc = 1;
  }
  if (rc == 0) printf("[untracked moment] PASS\n");
  return rc;
}

#endif  // ALASKA_ENABLE_CYCLE_COLLECTION

int main(int argc, char **argv) {
  const char *mode = argc > 1 ? argv[1] : "";
#if ALASKA_ENABLE_CYCLE_COLLECTION
  if (!strcmp(mode, "hold")) return test_hold();
  if (!strcmp(mode, "blocks")) return test_blocks();
  if (!strcmp(mode, "churn")) return test_churn();
  if (!strcmp(mode, "moment")) return test_moment();
#else
  if (!strcmp(mode, "hold") || !strcmp(mode, "blocks") || !strcmp(mode, "churn") ||
      !strcmp(mode, "moment")) {
    printf("[untracked %s] ALASKA_ENABLE_CYCLE_COLLECTION is off; skipping.\n", mode);
    return 0;
  }
#endif
  fprintf(stderr, "usage: %s hold|blocks|churn|moment\n", argv[0]);
  return 2;
}
