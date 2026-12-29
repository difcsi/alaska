// foreign-thread: a thread made without alaska's pthread_create (as a language runtime's are,
// that loads alaska later) joins with alaska_join_thread: what only its stack refers to stays,
// and it leaves when it ends, so barriers do not wait for it.
#include <alaska.h>
#include <dlfcn.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#if ALASKA_ENABLE_CYCLE_COLLECTION
struct node { long value; long pad[7]; };
struct node *g_slot;
static sem_t g_ready, g_go;

// On a thread of its own, so that no stack is left with a copy of the handle.
static void *put(void *arg) {
  g_slot = malloc(sizeof *g_slot);
  g_slot->value = 42;
  return NULL;
}

__attribute__((noinline)) static struct node *pop(void) {
  struct node *p = g_slot;
  g_slot = NULL;  // the count drops to 0: for the collector to consider
  return p;
}

// Whether the collector still has p to consider. It takes an object it collects off its list, whose
// memory may look the same until it is used again.
__attribute__((noinline)) static int still_considered(struct node *p) {
  void *list[256];
  size_t n = alaska_nullcount_snapshot(list, 256);
  for (size_t i = 0; i < n && i < 256; i++)
    if (list[i] == p) return 1;
  return 0;
}

static void *body(void *arg) {
  alaska_join_thread();
  alaska_join_thread();
  struct node *p = pop();
  sem_post(&g_ready);
  // One long call: a loop would have polls, where even a thread that did not join stops.
  sem_wait(&g_go);
  return (void *)(long)(still_considered(p) && p->value == 42);
}

static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec / 1e9;
}

#endif

int main(void) {
#if !ALASKA_ENABLE_CYCLE_COLLECTION
  printf("[foreign-thread] no collector; skipping.\n");
  return 0;
#else
  int (*create)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *) =
      dlsym(dlopen("libc.so.6", RTLD_NOW), "pthread_create");
  if (create == pthread_create) {
    printf("[foreign-thread] FAIL: no pthread_create but alaska's\n");
    return 1;
  }
  sem_init(&g_ready, 0, 0);
  sem_init(&g_go, 0, 0);
  pthread_t t;
  pthread_create(&t, NULL, put, NULL);
  pthread_join(t, NULL);
  create(&t, NULL, body, NULL);
  sem_wait(&g_ready);
  for (int i = 0; i < 20; i++) {
    alaska_collect_cycles();
    usleep(10 * 1000);
  }
  sem_post(&g_go);
  void *kept;
  pthread_join(t, &kept);
  if (!kept) {
    printf("[foreign-thread] FAIL: an object on the thread's stack was collected\n");
    return 1;
  }
  double start = now();
  for (int i = 0; i < 3; i++) alaska_collect_cycles();
  double took = now() - start;
  if (took > 0.9) {
    printf("[foreign-thread] FAIL: 3 collections took %.1f s once the thread had ended\n", took);
    return 1;
  }
  printf("[foreign-thread] PASS\n");
  return 0;
#endif
}
