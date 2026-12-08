// Integration test: libc calls that take handles nested in memory get raw addresses.
//
// The escape pass translates only a call's own arguments. preadv/pwritev take an iovec array,
// recvmsg a msghdr pointing to an iovec array, a name and a control buffer, and the exec and
// posix_spawn family argv/envp arrays of strings: here all of them live on the handle heap, so
// unless the stub (runtime/stub/net.c) translates what they point to, the kernel is handed
// handles and the call fails with EFAULT. Exits non-zero on any wrong result.
#define _GNU_SOURCE
#include <alaska.h>
#include <errno.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define N 64
#define SELF "/proc/self/exe"

extern char **environ;

static int fails;

static void check(const char *what, int ok, const char *how) {
  if (ok)
    printf("[stub_wrappers] PASS %s\n", what);
  else {
    printf("[stub_wrappers] FAIL %s: %s\n", what, how);
    fails++;
  }
}

static int is_handle(void *p) { return (intptr_t)p < 0; }

static char *hstr(const char *s) {
  char *p = malloc(strlen(s) + 1);
  strcpy(p, s);
  return p;
}

static struct iovec *hiov(char **b, char c) {
  struct iovec *v = malloc(2 * sizeof *v);
  for (int i = 0; i < 2; i++) {
    b[i] = malloc(N);
    memset(b[i], c, N);
    v[i].iov_base = b[i];
    v[i].iov_len = N;
  }
  return v;
}

static void test_preadv_pwritev(int fd) {
  char *b[2], d[2 * N];
  struct iovec *v = hiov(b, 'W');
  ssize_t n = pwritev(fd, v, 2, 100);
  int ok = n == 2 * N && pread(fd, d, 2 * N, 100) == 2 * N;
  for (int i = 0; ok && i < 2 * N; i++) ok = d[i] == 'W';
  check("pwritev", ok && is_handle(b[0]), n < 0 ? strerror(errno) : "wrong data");

  memset(d, 'R', sizeof d);
  pwrite(fd, d, 2 * N, 300);
  v = hiov(b, 'x');
  n = preadv(fd, v, 2, 300);
  ok = n == 2 * N;
  for (int i = 0; ok && i < N; i++) ok = b[0][i] == 'R' && b[1][i] == 'R';
  check("preadv", ok, n < 0 ? strerror(errno) : "wrong data");
}

// Sends "hello" and fd over a socketpair; receives them with everything on the heap.
static void test_recvmsg(int fd) {
  int sv[2];
  if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv)) {
    check("recvmsg", 0, "socketpair");
    return;
  }
  char cbuf[CMSG_SPACE(sizeof(int))];
  struct iovec sv_iov = {(char *)"hello", 5};
  struct msghdr s = {.msg_iov = &sv_iov, .msg_iovlen = 1, .msg_control = cbuf,
                     .msg_controllen = sizeof cbuf};
  struct cmsghdr *c = CMSG_FIRSTHDR(&s);
  c->cmsg_level = SOL_SOCKET;
  c->cmsg_type = SCM_RIGHTS;
  c->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(c), &fd, sizeof fd);
  if (sendmsg(sv[1], &s, 0) != 5) {
    check("recvmsg", 0, "sendmsg");
    return;
  }

  char *b[2];
  struct msghdr *m = calloc(1, sizeof *m);
  m->msg_iov = hiov(b, 'x');
  m->msg_iovlen = 2;
  m->msg_name = calloc(1, sizeof(struct sockaddr_un));
  m->msg_namelen = sizeof(struct sockaddr_un);
  m->msg_control = calloc(1, CMSG_SPACE(sizeof(int)));
  m->msg_controllen = CMSG_SPACE(sizeof(int));
  ssize_t n = recvmsg(sv[0], m, 0);
  int ok = n == 5 && !memcmp(b[0], "hello", 5) && !(m->msg_flags & MSG_CTRUNC);
  struct cmsghdr *r = ok ? CMSG_FIRSTHDR(m) : NULL;
  int got = -1;
  if (r && r->cmsg_type == SCM_RIGHTS) memcpy(&got, CMSG_DATA(r), sizeof got);
  struct stat a, z;
  ok = ok && got >= 0 && !fstat(fd, &a) && !fstat(got, &z) && a.st_ino == z.st_ino;
  check("recvmsg", ok && is_handle(m->msg_control), n < 0 ? strerror(errno) : "wrong data, name or control");
  close(sv[0]);
  close(sv[1]);
  if (got >= 0) close(got);
}

static char **hargv(const char *env) {
  char **a = malloc(5 * sizeof *a);
  a[0] = hstr("stub_wrappers");
  a[1] = hstr("child");
  a[2] = hstr("arg-ok");
  a[3] = hstr(env);
  a[4] = NULL;
  return a;
}

static char **henvp(void) {
  char **e = malloc(3 * sizeof *e);
  e[0] = hstr("STUB_WRAPPERS=env-ok");
  e[1] = hstr("PATH=/usr/bin:/bin");
  e[2] = NULL;
  return e;
}

enum { EXECV, EXECVE, EXECVP, EXECVPE };
static const char *exec_names[] = {"execv", "execve", "execvp", "execvpe"};

static void test_exec(int which) {
  int env = which == EXECVE || which == EXECVPE;
  char **a = hargv(env ? "env" : "noenv");
  char **e = henvp();
  char *self = hstr(SELF);
  pid_t pid = fork();
  if (pid == 0) {
    switch (which) {
      case EXECV: execv(self, a); break;
      case EXECVE: execve(self, a, e); break;
      case EXECVP: execvp(self, a); break;
      case EXECVPE: execvpe(self, a, e); break;
    }
    _exit(errno == EFAULT ? 100 : 101);
  }
  int st = 0;
  waitpid(pid, &st, 0);
  int code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
  check(exec_names[which], code == 7 && is_handle(a[2]),
        code == 100 ? "EFAULT" : code == 9 ? "the child got the wrong argv or envp" : "exec failed");
}

static void test_spawn(int p) {
  const char *name = p ? "posix_spawnp" : "posix_spawn";
  char **a = hargv("env");
  char **e = henvp();
  char *self = hstr(SELF);
  pid_t *pid = malloc(sizeof *pid);
  *pid = 0;
  int r = p ? posix_spawnp(pid, self, NULL, NULL, a, e) : posix_spawn(pid, self, NULL, NULL, a, e);
  int st = 0;
  if (r == 0 && *pid > 0) waitpid(*pid, &st, 0);
  int code = r == 0 && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
  check(name, code == 7, r ? strerror(r) : code == 9 ? "the child got the wrong argv or envp" : "no child");
}

int main(int argc, char **argv) {
  if (argc == 4 && !strcmp(argv[1], "child")) {
    const char *e = getenv("STUB_WRAPPERS");
    int ok = !strcmp(argv[2], "arg-ok") && (strcmp(argv[3], "env") || (e && !strcmp(e, "env-ok")));
    return ok ? 7 : 9;
  }
  setvbuf(stdout, NULL, _IONBF, 0);
  FILE *f = tmpfile();
  if (!f) return 2;
  test_preadv_pwritev(fileno(f));
  test_recvmsg(fileno(f));
  for (int i = EXECV; i <= EXECVPE; i++) test_exec(i);
  test_spawn(0);
  test_spawn(1);
  return fails != 0;
}
