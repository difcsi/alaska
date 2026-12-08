// Integration test: an object stays in place while a library call the stub wraps
// (runtime/stub/net.c) uses its raw address.
//
// A thread blocks in readv, writev, sendmsg or recvmsg on a buffer whose handle is only in a heap iovec
// array: the stub hands the kernel the buffer's raw address and must hold the handle until the
// call returns. The buffer sits above freed slots, so compaction would move it otherwise, and the
// kernel would read or write its old place. It must stay put while the call blocks, the data must
// arrive, and it must move once the call has returned -- so this cannot pass by compaction not
// running at all.
#define _GNU_SOURCE
#include <alaska.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#if !ALASKA_ENABLE_ANCHORAGE

int main(void) {
  printf("[stub_hold] ALASKA_ENABLE_ANCHORAGE is off; skipping.\n");
  return 0;
}

#else

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#define OBJ 1200
#define N 64
#define TAIL 16
#define FILLERS 256
#define WAIT_MS 2000
#define MASK 0x5a5a5a5a5a5a5a5aUL

static uintptr_t g_buf, g_iov, g_msg, g_raw, g_fill[FILLERS];
static int fds[2];
static size_t g_queued;
static volatile ssize_t got;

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

// The buffer above freed slots; its handle only in the iovec array (and XORed here). A second
// entry goes last, so no stale copy of the buffer's handle stays just below the stub's frame.
__attribute__((noinline)) static int setup(char c) {
  for (int i = 0; i < FILLERS; i++) g_fill[i] = (uintptr_t)malloc(OBJ) ^ MASK;
  char *b = malloc(OBJ);
  memset(b, c, OBJ);
  struct iovec *v = malloc(2 * sizeof *v);
  v[0].iov_base = b;
  v[0].iov_len = N;
  v[1].iov_base = malloc(TAIL);
  v[1].iov_len = TAIL;
  struct msghdr *m = calloc(1, sizeof *m);
  m->msg_iov = v;
  m->msg_iovlen = 2;
  g_buf = (uintptr_t)b ^ MASK;
  g_iov = (uintptr_t)v ^ MASK;
  g_msg = (uintptr_t)m ^ MASK;
  g_raw = (uintptr_t)alaska_translate(b) ^ MASK;
  for (int i = 0; i < FILLERS; i++) free((void *)(g_fill[i] ^ MASK));
  return (intptr_t)b < 0;
}

__attribute__((noinline)) static int in_place1(void) {
  return ((uintptr_t)alaska_translate((void *)(g_buf ^ MASK)) ^ MASK) == g_raw;
}

// Leaves no copy of the handle on this stack for a barrier to find.
__attribute__((noinline)) static int in_place(void) {
  int r = in_place1();
  scrub();
  return r;
}

__attribute__((noinline)) static int filled1(char c) {
  char *b = (char *)(g_buf ^ MASK);
  for (int i = 0; i < N; i++)
    if (b[i] != c) return 0;
  return 1;
}

__attribute__((noinline)) static int filled(char c) {
  int r = filled1(c);
  scrub();
  return r;
}

// Fill fd until a write would block; the blocking writer then waits for g_queued bytes to go.
static void fill(int fd, int sock) {
  char junk[4096];
  memset(junk, 'f', sizeof junk);
  g_queued = 0;
  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
  size_t sizes[] = {sizeof junk, 1};
  for (int i = 0; i < 2; i++) {
    for (;;) {
      ssize_t n = sock ? send(fd, junk, sizes[i], MSG_DONTWAIT) : write(fd, junk, sizes[i]);
      if (n <= 0) break;
      g_queued += n;
    }
  }
  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
}

// Drain the filler, then read what the blocked writer sent: N bytes of c, then TAIL more.
static int drain(int fd, char c) {
  char b[4096];
  size_t left = g_queued, want = N + TAIL, have = 0;
  char sent[N + TAIL];
  while (left) {
    ssize_t n = read(fd, b, left < sizeof b ? left : sizeof b);
    if (n <= 0) return 0;
    left -= n;
  }
  while (have < want) {
    ssize_t n = read(fd, sent + have, want - have);
    if (n <= 0) return 0;
    have += n;
  }
  for (int i = 0; i < N; i++)
    if (sent[i] != c) return 0;
  return 1;
}

static void *do_readv(void *a) {
  scrub();
  got = readv(fds[0], (struct iovec *)(g_iov ^ MASK), 2);
  return a;
}

static void *do_writev(void *a) {
  scrub();
  got = writev(fds[1], (struct iovec *)(g_iov ^ MASK), 2);
  return a;
}

static void *do_sendmsg(void *a) {
  scrub();
  got = sendmsg(fds[1], (struct msghdr *)(g_msg ^ MASK), 0);
  return a;
}

static void *do_recvmsg(void *a) {
  scrub();
  got = recvmsg(fds[0], (struct msghdr *)(g_msg ^ MASK), 0);
  return a;
}

enum { READV, WRITEV, SENDMSG, RECVMSG };
static const char *names[] = {"readv", "writev", "sendmsg", "recvmsg"};
static void *(*ops[])(void *) = {do_readv, do_writev, do_sendmsg, do_recvmsg};

static int run(int op) {
  const char *name = names[op];
  char c = 'A' + op;
  int reads = op == READV || op == RECVMSG;
  if (op >= SENDMSG ? socketpair(AF_UNIX, SOCK_STREAM, 0, fds) : pipe(fds)) return 0;
  if (!setup(reads ? 'x' : c)) {
    printf("[stub_hold] FAIL %s: the buffer is not a handle\n", name);
    return 0;
  }
  if (!reads) fill(fds[1], op == SENDMSG);
  got = -2;
  pthread_t t;
  scrub();  // pthread_create copies stale words of this stack into the new thread's (its sigmask)
  pthread_create(&t, NULL, ops[op], NULL);
  int stayed = 1;
  unsigned long t0 = now_ms();
  while (stayed && now_ms() - t0 < WAIT_MS) {
    if (!in_place()) stayed = 0;
    usleep(20 * 1000);
  }
  int data;
  if (reads) {
    char d[N];
    memset(d, c, N);
    if (write(fds[1], d, N) != N) return 0;
    pthread_join(t, NULL);
    data = got == N && filled(c);
  } else {
    data = drain(fds[0], c);
    pthread_join(t, NULL);
    data = data && got == N + TAIL;
  }
  close(fds[0]);
  close(fds[1]);
  if (!stayed || !data) {
    printf("[stub_hold] FAIL %s: the buffer %s while the call blocked; returned %zd, data %s\n", name,
           stayed ? "stayed" : "moved", got, data ? "intact" : "wrong");
    return 0;
  }
  // The call has returned: the buffer may move again, compaction is running.
  t0 = now_ms();
  while (in_place() && now_ms() - t0 < 10000) usleep(20 * 1000);
  if (in_place()) {
    printf("[stub_hold] FAIL %s: not moved within 10 s of the call returning\n", name);
    return 0;
  }
  printf("[stub_hold] PASS %s: in place for %d ms while blocked, moved %lu ms after\n", name, WAIT_MS,
         now_ms() - t0);
  return 1;
}

int main(void) {
  int ok = 1;
  for (int op = READV; op <= RECVMSG; op++) ok &= run(op);
  return !ok;
}

#endif
