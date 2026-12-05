#include <gtest/gtest.h>
#include <alaska.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdint.h>
#include <sys/wait.h>
#include <unistd.h>
#include <string>

// alaska with no liballocs: none of its hooks resolves, and every free is
// alaska's own, as before the hand-off. A binary of its own, since the other rt
// tests are linked with liballocs' hooks.

static std::string load_messages(void) {
  int fds[2];
  if (pipe(fds) != 0) return "pipe failed";
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_adddup2(&fa, fds[1], 2);
  posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
  posix_spawn_file_actions_addclose(&fa, fds[0]);
  char self[] = "/proc/self/exe", list[] = "--gtest_list_tests";
  char *argv[] = {self, list, nullptr};
  pid_t pid;
  extern char **environ;
  int rc = posix_spawn(&pid, "/proc/self/exe", &fa, nullptr, argv, environ);
  posix_spawn_file_actions_destroy(&fa);
  close(fds[1]);
  std::string out;
  char buf[512];
  ssize_t n;
  while ((n = read(fds[0], buf, sizeof buf)) > 0) out.append(buf, (size_t)n);
  close(fds[0]);
  if (rc == 0) waitpid(pid, nullptr, 0);
  return out;
}

static void drain(void) {
#if ALASKA_ENABLE_REFCOUNT
  alaska_refcount_reclaim();
#endif
}

TEST(NoLiballocs, NothingIsSaidAtLoad) {
  std::string err = load_messages();
  EXPECT_EQ(err.find("liballocs"), std::string::npos) << err;
}

// The program's free frees, a raw object at once, a handle after the drain.
TEST(NoLiballocs, ProgramFreeFrees) {
  void *p = alaska_halloc(8192);
  alaska_hfree(p);
  EXPECT_EQ(alaska_object_base(p), nullptr);
  void *h = alaska_halloc(40);
  alaska_program_free(h);
  drain();
  EXPECT_EQ(alaska_liballocs_backing_base(h), nullptr);
  void *q = alaska_halloc(40);
  EXPECT_EQ(alaska_hrealloc(q, 0), nullptr);
  drain();
  EXPECT_EQ(alaska_liballocs_backing_base(q), nullptr);
}

#if ALASKA_ENABLE_REFCOUNT && ALASKA_ENABLE_CYCLE_COLLECTION
// A referenced handle the program frees is freed: the program's word, as in C.
TEST(NoLiballocs, ProgramFreeOfAReferencedHandleFreesIt) {
  void *h = alaska_halloc(40);
  alaska_inc_refcount(h);
  alaska_hfree(h);
  drain();
  EXPECT_FALSE(alaska_is_live_handle(h));
}

static uintptr_t hide(void *h) { return ~(uintptr_t)h; }
static void *unhide(uintptr_t x) { return (void *)~x; }
__attribute__((noinline)) static void scrub(void) {
  volatile char buf[64 * 1024];
  for (size_t i = 0; i < sizeof(buf); i += 8) *(volatile uint64_t *)&buf[i] = 0;
  __asm__ volatile("xor %%eax, %%eax\n\txor %%ecx, %%ecx\n\txor %%edx, %%edx\n\t"
                   "xor %%esi, %%esi\n\txor %%edi, %%edi\n\txor %%r8d, %%r8d\n\t"
                   "xor %%r9d, %%r9d\n\txor %%r10d, %%r10d\n\txor %%r11d, %%r11d" ::
                       : "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "memory");
}
#define CLEAR_SAVED_REGS()                                                         \
  __asm__ volatile("xor %%ebx, %%ebx\n\txor %%r12d, %%r12d\n\txor %%r13d, %%r13d\n\t" \
                   "xor %%r14d, %%r14d\n\txor %%r15d, %%r15d" ::                       \
                       : "rbx", "r12", "r13", "r14", "r15", "memory")
__attribute__((noinline)) static uintptr_t dead_object(void) {
  void *h = alaska_halloc(32);
  alaska_inc_refcount(h);
  alaska_dec_refcount(h);
  return hide(h);
}

// The GC frees a dead handle itself.
TEST(NoLiballocs, TheGCFreesADeadHandle) {
  volatile uintptr_t h = dead_object();
  CLEAR_SAVED_REGS();
  scrub();
  alaska_refcount_reclaim();
  EXPECT_FALSE(alaska_is_live_handle(unhide(h)));
}
#endif
