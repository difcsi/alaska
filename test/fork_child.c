// fork() from an alaska program. Two things a child must have:
//  (lock) a fork while the barrier thread holds the runtime's locks: the child
//         must not find them held (here main blocks SIGUSR2, so a barrier waits
//         for it a whole second with every thread cache locked);
//  (thread) a barrier thread of its own, as the parent has.
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/wait.h>
#include <unistd.h>

static int threads(void) {
  int n = 0;
  DIR *d = opendir("/proc/self/task");
  struct dirent *e;
  while ((e = readdir(d))) n += e->d_name[0] != '.';
  closedir(d);
  return n;
}

// Child: allocate and free (with a 5 s alarm as a deadlock guard), then report
// how many threads it has after a moment (itself plus a barrier thread: 2).
static void child(void) {
  alarm(5);
  free(malloc(16));
  usleep(200 * 1000);
  _exit(threads() >= 2 ? 0 : 3);
}

static int run_fork(const char *what) {
  pid_t p = fork();
  if (p == 0) child();
  int st;
  while (waitpid(p, &st, 0) < 0) {}  // a barrier's signal interrupts it

  if (WIFSIGNALED(st) && WTERMSIG(st) == SIGALRM) {
    printf("[%s] FAIL: the child hung on its first allocation (killed after 5 s)\n", what);
    return 1;
  }
  if (WIFEXITED(st) && WEXITSTATUS(st) == 3) {
    printf("[%s] FAIL: the child has no barrier thread\n", what);
    return 1;
  }
  if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
    printf("[%s] FAIL: child status %d\n", what, st);
    return 1;
  }
  printf("[%s] PASS\n", what);
  return 0;
}

static void *forker(void *arg) {
  free(malloc(16));
  usleep(400 * 1000);  // a barrier is now waiting for main, its locks held
  *(int *)arg = run_fork("fork during a barrier");
  return NULL;
}

int main(void) {
  int bad = 0;
  free(malloc(16));
  bad |= run_fork("plain fork");
  sigset_t s;
  sigemptyset(&s);
  sigaddset(&s, SIGUSR2);
  pthread_sigmask(SIG_BLOCK, &s, NULL);
  int r = 0;
  pthread_t t;
  pthread_create(&t, NULL, forker, &r);
  pthread_join(t, NULL);
  pthread_sigmask(SIG_UNBLOCK, &s, NULL);
  bad |= r;
  printf(bad ? "FAIL\n" : "PASS\n");
  return bad;
}
