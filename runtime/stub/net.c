#define _GNU_SOURCE
#include <alaska.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <spawn.h>
#include <unistd.h>
#include <stdio.h>
#include <assert.h>
#include <dlfcn.h>

// The kernel gets raw addresses, so their objects must not move during the call.
// The barrier holds every handle it finds on a stopped thread's stack: keep the
// handles in hold[] until the call returns. KEEP makes hold[] escape, so its stores
// stay ahead of each call and cannot be dropped.
#define KEEP(hold) __asm__ volatile("" : : "r"(hold) : "memory")

// Translate iov into vecs, its handles into hold.
static void leak_iov(struct iovec *vecs, void **hold, const struct iovec *iov, size_t n) {
  for (size_t i = 0; i < n; i++) {
    hold[i] = iov[i].iov_base;
    vecs[i] = iov[i];
    vecs[i].iov_base = __alaska_leak(hold[i]);
  }
}

static size_t count(char *const *v) {
  size_t n = 0;
  if (v) while (v[n]) n++;
  return n;
}

// Translate the n strings of v into a (null-terminated), their handles into hold.
static char **leak_strs(char **a, void **hold, char *const *v, size_t n) {
  if (!v) return NULL;
  for (size_t i = 0; i < n; i++) {
    hold[i] = v[i];
    a[i] = __alaska_leak(hold[i]);
  }
  a[n] = NULL;
  return a;
}

// to get memcached working...
ssize_t sendmsg(int fd, const struct msghdr *msg, int flags) {
  static __typeof(sendmsg) *real_sendmsg = NULL;
  if (real_sendmsg == NULL) {
    real_sendmsg = dlsym(RTLD_NEXT, "sendmsg");
		assert(real_sendmsg != sendmsg);
  }
  // printf("real send msg = %p\n", real_sendmsg);

  // copy the message
  struct msghdr fixed_msg = *msg;
  // DANGER: allocate vecs
  struct iovec vecs[msg->msg_iovlen];
  void *hold[msg->msg_iovlen + 2];
  KEEP(hold);
  // Leak/translate the name and control
  hold[0] = fixed_msg.msg_name;
  hold[1] = fixed_msg.msg_control;
  fixed_msg.msg_name = __alaska_leak(hold[0]);
  fixed_msg.msg_control = __alaska_leak(hold[1]);
  // Use those vecs from the stack
  fixed_msg.msg_iov = vecs;
  // Leak/translate each vec base address
  leak_iov(vecs, hold + 2, msg->msg_iov, msg->msg_iovlen);

  ssize_t r = real_sendmsg(fd, &fixed_msg, flags);
  KEEP(hold);
  return r;
}


ssize_t recvmsg(int fd, struct msghdr *msg, int flags) {
  static __typeof(recvmsg) *real = NULL;
  if (real == NULL) {
    real = dlsym(RTLD_NEXT, "recvmsg");
    assert(real != recvmsg);
  }
  struct msghdr fixed_msg = *msg;
  struct iovec vecs[msg->msg_iovlen];
  void *hold[msg->msg_iovlen + 2];
  KEEP(hold);
  hold[0] = fixed_msg.msg_name;
  hold[1] = fixed_msg.msg_control;
  fixed_msg.msg_name = __alaska_leak(hold[0]);
  fixed_msg.msg_control = __alaska_leak(hold[1]);
  fixed_msg.msg_iov = vecs;
  leak_iov(vecs, hold + 2, msg->msg_iov, msg->msg_iovlen);

  ssize_t r = real(fd, &fixed_msg, flags);
  KEEP(hold);
  // The kernel wrote these back to the copy
  msg->msg_namelen = fixed_msg.msg_namelen;
  msg->msg_controllen = fixed_msg.msg_controllen;
  msg->msg_flags = fixed_msg.msg_flags;
  return r;
}


// to get redis working...
ssize_t writev(int fd, const struct iovec *iov, int iovcnt) {
  static __typeof(writev) *real = NULL;
  if (real == NULL) {
    real = dlsym(RTLD_NEXT, "writev");
    assert(real != writev);
  }
  // DANGER: allocate vecs
  struct iovec vecs[iovcnt];
  void *hold[iovcnt];
  KEEP(hold);
  // Leak/translate each vec base address
  leak_iov(vecs, hold, iov, iovcnt);

  ssize_t r = real(fd, vecs, iovcnt);
  KEEP(hold);
  return r;
}

ssize_t readv(int fd, const struct iovec *iov, int iovcnt) {
  static __typeof(readv) *real = NULL;
  if (real == NULL) {
    real = dlsym(RTLD_NEXT, "readv");
    assert(real != readv);
  }
  // DANGER: allocate vecs
  struct iovec vecs[iovcnt];
  void *hold[iovcnt];
  KEEP(hold);
  // Leak/translate each vec base address
  leak_iov(vecs, hold, iov, iovcnt);

  ssize_t r = real(fd, vecs, iovcnt);
  KEEP(hold);
  return r;
}


ssize_t preadv(int fd, const struct iovec *iov, int iovcnt, off_t off) {
  static __typeof(preadv) *real = NULL;
  if (real == NULL) {
    real = dlsym(RTLD_NEXT, "preadv");
    assert(real != preadv);
  }
  struct iovec vecs[iovcnt];
  void *hold[iovcnt];
  KEEP(hold);
  leak_iov(vecs, hold, iov, iovcnt);

  ssize_t r = real(fd, vecs, iovcnt, off);
  KEEP(hold);
  return r;
}

ssize_t pwritev(int fd, const struct iovec *iov, int iovcnt, off_t off) {
  static __typeof(pwritev) *real = NULL;
  if (real == NULL) {
    real = dlsym(RTLD_NEXT, "pwritev");
    assert(real != pwritev);
  }
  struct iovec vecs[iovcnt];
  void *hold[iovcnt];
  KEEP(hold);
  leak_iov(vecs, hold, iov, iovcnt);

  ssize_t r = real(fd, vecs, iovcnt, off);
  KEEP(hold);
  return r;
}


// argv and envp: arrays of strings. The real function is called through a
// pointer, so its own arguments are not escaped either: translate them too.
static int do_exec(__typeof(execve) *real, const char *path, char *const argv[], char *const envp[]) {
  size_t na = count(argv), ne = count(envp);
  char *a[na + 1], *e[ne + 1];
  void *hold[na + ne + 1];
  KEEP(hold);
  hold[0] = (void *)path;
  int r = real(__alaska_leak(hold[0]), leak_strs(a, hold + 1, argv, na),
      leak_strs(e, hold + 1 + na, envp, ne));
  KEEP(hold);
  return r;
}

int execve(const char *path, char *const argv[], char *const envp[]) {
  static __typeof(execve) *real = NULL;
  if (real == NULL) {
    real = dlsym(RTLD_NEXT, "execve");
    assert(real != execve);
  }
  return do_exec(real, path, argv, envp);
}

int execvpe(const char *file, char *const argv[], char *const envp[]) {
  static __typeof(execvpe) *real = NULL;
  if (real == NULL) {
    real = dlsym(RTLD_NEXT, "execvpe");
    assert(real != execvpe);
  }
  return do_exec(real, file, argv, envp);
}

int execv(const char *path, char *const argv[]) { return execve(path, argv, environ); }

int execvp(const char *file, char *const argv[]) { return execvpe(file, argv, environ); }

static int do_spawn(__typeof(posix_spawn) *real, pid_t *pid, const char *path,
    const posix_spawn_file_actions_t *fa, const posix_spawnattr_t *attr, char *const argv[],
    char *const envp[]) {
  size_t na = count(argv), ne = count(envp);
  char *a[na + 1], *e[ne + 1];
  void *hold[na + ne + 4];
  KEEP(hold);
  hold[0] = pid;
  hold[1] = (void *)path;
  hold[2] = (void *)fa;
  hold[3] = (void *)attr;
  int r = real(__alaska_leak(hold[0]), __alaska_leak(hold[1]), __alaska_leak(hold[2]),
      __alaska_leak(hold[3]), leak_strs(a, hold + 4, argv, na), leak_strs(e, hold + 4 + na, envp, ne));
  KEEP(hold);
  return r;
}

int posix_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *fa,
    const posix_spawnattr_t *attr, char *const argv[], char *const envp[]) {
  static __typeof(posix_spawn) *real = NULL;
  if (real == NULL) {
    real = dlsym(RTLD_NEXT, "posix_spawn");
    assert(real != posix_spawn);
  }
  return do_spawn(real, pid, path, fa, attr, argv, envp);
}

int posix_spawnp(pid_t *pid, const char *file, const posix_spawn_file_actions_t *fa,
    const posix_spawnattr_t *attr, char *const argv[], char *const envp[]) {
  static __typeof(posix_spawnp) *real = NULL;
  if (real == NULL) {
    real = dlsym(RTLD_NEXT, "posix_spawnp");
    assert(real != posix_spawnp);
  }
  return do_spawn(real, pid, file, fa, attr, argv, envp);
}
