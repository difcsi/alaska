// The barrier's signal must not make a blocking system call fail with EINTR.
// main blocks in read() on a pipe for 2s while the periodic barrier runs;
// a thread writes once 2s have passed (sleeping in a loop: an interrupted
// sleep still returns early, as POSIX has it).
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

static int fds[2];

static double now(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void *writer(void *arg) {
  double end = now() + 2;
  while (now() < end)
    usleep(100000);
  if (write(fds[1], "x", 1) != 1) return (void *)1;
  return NULL;
}

int main(void) {
  pthread_t t;
  char c;
  if (pipe(fds) != 0 || pthread_create(&t, NULL, writer, NULL) != 0) return 2;
  ssize_t n = read(fds[0], &c, 1);
  int err = errno;
  pthread_join(t, NULL);
  if (n != 1) {
    printf("[barrier-restart] FAIL: read returned %zd (%s)\n", n, n < 0 ? (err == EINTR ? "EINTR" : "error") : "eof");
    return 1;
  }
  printf("[barrier-restart] PASS: read was not interrupted\n");
  return 0;
}
