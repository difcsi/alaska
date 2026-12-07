// Integration test: a barrier that fails says why on stderr, once, and nothing on stdout.
//
// A thread that blocks SIGUSR2 never stops for the barrier, so the periodic barrier fails (after
// signalling it for about a second) every time it is tried. For about 3 s that thread blocks the
// signal in one long sleep while main allocates in a loop, with the program's stdout and stderr each going to a
// file. stdout must stay empty; stderr must carry exactly one message from the runtime, naming the
// signal.
#include <alaska.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void *blocker(void *arg) {
  (void)arg;
  sigset_t s;
  sigemptyset(&s);
  sigaddset(&s, SIGUSR2);
  pthread_sigmask(SIG_BLOCK, &s, NULL);
  // One call into libc and no compiled code, so no poll: the thread cannot join by one either.
  sleep(3);
  return NULL;
}

int main(void) {
  void *keep = malloc(16);  // the runtime's barrier thread starts here

  fflush(stdout);
  int out = dup(1), err = dup(2);
  FILE *fo = tmpfile(), *fe = tmpfile();
  if (out < 0 || err < 0 || !fo || !fe || dup2(fileno(fo), 1) < 0 || dup2(fileno(fe), 2) < 0) {
    perror("[barrier_stderr] redirecting");
    return 1;
  }

  pthread_t t;
  pthread_create(&t, NULL, blocker, NULL);

  unsigned long t0 = alaska_timestamp(), n = 0;
  while (alaska_timestamp() - t0 < 3000UL * 1000 * 1000) {
    void *p = malloc(64 + n % 64);
    memset(p, 1, 64);
    free(p);
    n++;
  }
  pthread_join(t, NULL);

  fflush(stdout);
  fflush(stderr);
  struct stat so, se;
  fstat(fileno(fo), &so);
  fstat(fileno(fe), &se);
  char buf[1000] = {0};
  pread(fileno(fe), buf, sizeof(buf) - 1, 0);
  char sout[200] = {0};
  pread(fileno(fo), sout, sizeof(sout) - 1, 0);
  dup2(out, 1);
  dup2(err, 2);

  int said = 0;
  for (char *c = buf; (c = strstr(c, "alaska: barrier")); c++) said++;
  if (so.st_size != 0) {
    printf("[barrier_stderr] FAIL: %ld bytes on stdout, starting: %s\n", (long)so.st_size, sout);
    return 1;
  }
  if (said != 1) {
    printf("[barrier_stderr] FAIL: stderr says it %d times, not once; it holds: %s\n", said, buf);
    return 1;
  }
  free(keep);
  printf("[barrier_stderr] PASS: stdout empty, stderr said it once (%lu allocations)\n", n);
  return 0;
}
