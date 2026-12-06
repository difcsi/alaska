#pragma once
#include <dlfcn.h>
#include <pthread.h>
#include <stddef.h>
#include <functional>

// A thread made by libc's pthread_create, not libalaska's wrapper: as a library's
// thread is when its call binds to libc's, or one that runs before libalaska is
// loaded. The barrier has never heard of it.
class LibcThread {
 public:
  explicit LibcThread(std::function<void()> fn) {
    using create_t = int (*)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
    static create_t create = [] {
      void *libc = dlopen("libc.so.6", RTLD_NOW | RTLD_NOLOAD);
      return libc ? (create_t)dlsym(libc, "pthread_create") : nullptr;
    }();
    ok_ = create != nullptr &&
          create(&t_, nullptr, run, new std::function<void()>(std::move(fn))) == 0;
  }
  bool ok(void) const { return ok_; }
  void join(void) {
    if (ok_) pthread_join(t_, nullptr);
    ok_ = false;
  }
  ~LibcThread() { join(); }

 private:
  static void *run(void *arg) {
    auto *fn = (std::function<void()> *)arg;
    (*fn)();
    delete fn;
    return nullptr;
  }
  pthread_t t_;
  bool ok_ = false;
};

// The slots the barrier has taken for threads it found unregistered (see
// barrier.cpp); weak, so that a build without them fails the test, not the link.
namespace alaska::barrier {
  __attribute__((weak)) size_t untracked_slots(void);
}
