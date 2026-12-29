// Each thread has its own copy of a shared library's thread-local variables, whether
// the library is loaded at start or (given as an argument) by dlopen.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

#define CALLS 1000

__thread long in_main;

static long (*bump)(long *);
static pthread_barrier_t both;
static int failed;

static void *run(void *arg) {
  long *p = malloc(sizeof(*p));
  *p = 0;
  for (long i = 1; i <= CALLS; i++) {
    pthread_barrier_wait(&both);
    long got = bump(p);
    if (got != 3 * i || *p != i || in_main != i) {
      printf("call %ld: got %ld, want %ld\n", i, got, 3 * i);
      __atomic_store_n(&failed, 1, __ATOMIC_RELAXED);
    }
  }
  free(p);
  return NULL;
}

int main(int argc, char **argv) {
  void *lib = argc > 1 ? dlopen(argv[1], RTLD_NOW) : RTLD_DEFAULT;
  if (argc < 2 || lib) bump = (long (*)(long *))dlsym(lib, "shared_tls_bump");
  if (!bump) {
    printf("FAIL: %s\n", dlerror());
    return 1;
  }

  pthread_t other;
  pthread_barrier_init(&both, NULL, 2);
  pthread_create(&other, NULL, run, NULL);
  run(NULL);
  pthread_join(other, NULL);
  if (failed) {
    printf("FAIL: two threads share a thread-local variable\n");
    return 1;
  }
  printf("PASS: a library's thread-local variables, %s\n", argc > 1 ? "dlopen" : "loaded at start");
  return 0;
}
