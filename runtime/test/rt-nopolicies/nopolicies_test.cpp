#include <gtest/gtest.h>
#include <alaska.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include <string>

// alaska with a liballocs built without lifetime policies (its configure's
// default): it is told of allocations and frees, and has no policies to ask
// about. A binary of its own, since which hooks resolve is fixed at load.

extern "C" void __liballocs_notify_alaska_alloc(void *, unsigned long) {}
extern "C" void __liballocs_notify_alaska_free(void *) {}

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

// No release hand-off, but nothing to hand off either: no warning.
TEST(NoPolicies, NothingIsSaidAtLoad) {
  std::string err = load_messages();
  EXPECT_EQ(err.find("liballocs"), std::string::npos) << err;
}

// The program's free is alaska's own, as with an older liballocs.
TEST(NoPolicies, ProgramFreeFrees) {
  void *p = alaska_halloc(8192);
  alaska_hfree(p);
  EXPECT_EQ(alaska_object_base(p), nullptr);
}
