// main calls pthread_exit and its worker ends 300 ms later: glibc then ends the
// process, exit(0), as its last thread exits. The runtime's barrier thread must
// not keep it alive; the main-exit target runs this under a timeout. Nor may a
// barrier in that window wait for the dead main and fail: the worker fails the
// test if one said so on stderr, which it holds in a pipe meanwhile.
#define _GNU_SOURCE /* for pipe2 */
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int err_pipe[2], real_err;

static void *worker(void *arg) {
  struct timespec ts = {0, 300 * 1000 * 1000};
  while (nanosleep(&ts, &ts) != 0) {}  // a barrier's signal cuts it short
  free(malloc(16));
  char buf[4096];
  ssize_t n = read(err_pipe[0], buf, sizeof(buf) - 1);
  dup2(real_err, STDERR_FILENO);
  if (n <= 0) return NULL;
  buf[n] = '\0';
  fputs(buf, stderr);
  if (strstr(buf, "barrier abandoned")) exit(1);
  return NULL;
}

int main(void) {
  pthread_t t;
  free(malloc(16));
  real_err = dup(STDERR_FILENO);
  if (pipe2(err_pipe, O_NONBLOCK) != 0) return 2;
  dup2(err_pipe[1], STDERR_FILENO);
  pthread_create(&t, NULL, worker, NULL);
  pthread_exit(NULL);
}
