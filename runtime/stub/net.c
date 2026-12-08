#define _GNU_SOURCE
#include <alaska.h>
#include <sys/types.h>
#include <sys/socket.h>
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
