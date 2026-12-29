// Atomic read-modify-writes and compare-and-swaps through a handle: the address must be
// translated, as a load's or a store's is. Checks what each returns and leaves in memory,
// from one thread and from several.

#include <alaska.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define THREADS 4
#define ROUNDS 20000

struct node {
  long value;
};

struct obj {
  long pad;
  long l;
  int i;
  short s;
  char c;
  _Atomic long al;
  _Atomic int ai;
  struct node *p;
  _Atomic(struct node *) ap;
  int lock;
  long guarded;
};

static int failures;

#define CHECK(cond)                                                      \
  do {                                                                   \
    if (!(cond)) {                                                       \
      fprintf(stderr, "[atomic_rmw] FAIL line %d: %s\n", __LINE__, #cond); \
      failures++;                                                        \
    }                                                                    \
  } while (0)

__attribute__((noinline)) static void sync_ops(struct obj *o) {
  o->l = 10;
  CHECK(__sync_fetch_and_add(&o->l, 5) == 10 && o->l == 15);
  CHECK(__sync_sub_and_fetch(&o->l, 3) == 12 && o->l == 12);
  CHECK(__sync_fetch_and_or(&o->l, 3) == 12 && o->l == 15);
  CHECK(__sync_fetch_and_and(&o->l, 6) == 15 && o->l == 6);
  CHECK(__sync_fetch_and_xor(&o->l, 5) == 6 && o->l == 3);
  CHECK(__sync_fetch_and_nand(&o->l, 1) == 3 && o->l == ~1L);
  CHECK(__sync_lock_test_and_set(&o->l, 7) == ~1L && o->l == 7);

  CHECK(__sync_bool_compare_and_swap(&o->l, 7, 8) && o->l == 8);
  CHECK(!__sync_bool_compare_and_swap(&o->l, 7, 9) && o->l == 8);
  CHECK(__sync_val_compare_and_swap(&o->l, 8, 9) == 8 && o->l == 9);
  CHECK(__sync_val_compare_and_swap(&o->l, 8, 10) == 9 && o->l == 9);

  o->i = o->s = o->c = 1;
  CHECK(__sync_fetch_and_add(&o->i, 1) == 1 && o->i == 2);
  CHECK(__sync_fetch_and_add(&o->s, 1) == 1 && o->s == 2);
  CHECK(__sync_fetch_and_add(&o->c, 1) == 1 && o->c == 2);
  CHECK(__sync_bool_compare_and_swap(&o->c, 2, 3) && o->c == 3 && o->s == 2);
}

__attribute__((noinline)) static void c11_ops(struct obj *o) {
  atomic_init(&o->al, 10);
  CHECK(atomic_fetch_add(&o->al, 5) == 10 && atomic_load(&o->al) == 15);
  CHECK(atomic_fetch_sub(&o->al, 3) == 15 && atomic_load(&o->al) == 12);
  CHECK(atomic_exchange_explicit(&o->al, 7, memory_order_acq_rel) == 12 && o->al == 7);

  long expected = 7;
  CHECK(atomic_compare_exchange_strong(&o->al, &expected, 8) && expected == 7 && o->al == 8);
  CHECK(!atomic_compare_exchange_strong(&o->al, &expected, 9) && expected == 8 && o->al == 8);

  atomic_init(&o->ai, 1);
  int want = atomic_load(&o->ai);
  while (!atomic_compare_exchange_weak(&o->ai, &want, want * 2)) {}
  CHECK(o->ai == 2);
}

// The nodes stay referenced from `held` (plain stores): an exchange is not counted.
static struct node *held[2];

__attribute__((noinline)) static void pointer_ops(struct obj *o) {
  for (int i = 0; i < 2; i++) {
    held[i] = (struct node *)halloc(sizeof(struct node));
    held[i]->value = i + 1;
  }
  o->p = NULL;
  CHECK(__sync_val_compare_and_swap(&o->p, NULL, held[0]) == NULL && o->p->value == 1);
  CHECK(!__sync_bool_compare_and_swap(&o->p, held[1], NULL) && o->p == held[0]);
  CHECK(__sync_lock_test_and_set(&o->p, held[1])->value == 1 && o->p->value == 2);

  atomic_init(&o->ap, held[0]);
  struct node *old = held[1];
  CHECK(!atomic_compare_exchange_strong(&o->ap, &old, held[1]) && old->value == 1);
  CHECK(atomic_compare_exchange_strong(&o->ap, &old, held[1]));
  CHECK(atomic_exchange(&o->ap, NULL)->value == 2 && atomic_load(&o->ap) == NULL);
}

// The same on a global and on the stack: those are not handles.
static struct obj global;

__attribute__((noinline)) static void raw_ops(void) {
  struct obj local;
  sync_ops(&global);
  c11_ops(&global);
  pointer_ops(&global);
  sync_ops(&local);
  global.l = 1;
  CHECK(__sync_fetch_and_add(&global.l, 1) == 1 && global.l == 2);
  CHECK(__sync_bool_compare_and_swap(&global.l, 2, 3) && global.l == 3);
}

static pthread_barrier_t start;

static void *worker(void *arg) {
  struct obj *o = (struct obj *)arg;
  pthread_barrier_wait(&start);
  for (int i = 0; i < ROUNDS; i++) {
    __sync_fetch_and_add(&o->l, 1);
    long old = atomic_load(&o->al);
    while (!atomic_compare_exchange_weak(&o->al, &old, old + 1)) {}
  }
  for (int i = 0; i < ROUNDS / 10; i++) {
    while (__sync_lock_test_and_set(&o->lock, 1)) {}
    o->guarded++;
    __sync_lock_release(&o->lock);
  }
  return NULL;
}

int main(void) {
  struct obj *o = (struct obj *)hcalloc(1, sizeof(struct obj));
  CHECK((intptr_t)o < 0);

  sync_ops(o);
  c11_ops(o);
  pointer_ops(o);
  raw_ops();

  o->l = 0;
  atomic_store(&o->al, 0);
  pthread_t th[THREADS];
  pthread_barrier_init(&start, NULL, THREADS);
  for (int i = 0; i < THREADS; i++) pthread_create(&th[i], NULL, worker, o);
  for (int i = 0; i < THREADS; i++) pthread_join(th[i], NULL);
  CHECK(o->l == (long)THREADS * ROUNDS);
  CHECK(atomic_load(&o->al) == (long)THREADS * ROUNDS);
  CHECK(o->guarded == (long)THREADS * (ROUNDS / 10));

  if (failures) return 1;
  printf("[atomic_rmw] PASS\n");
  return 0;
}
