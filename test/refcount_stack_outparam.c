// A pointer store through an out-parameter into the caller's uninitialised stack slot. The slot
// held a stale copy of a child handle from an earlier frame at the same depth, and the store's
// decrement took the child, still referenced from the heap, to 0: the next barrier freed it.
// The same for a struct copied out (a memcpy over the slot). Self-checks.

#include <alaska.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#if !ALASKA_ENABLE_CYCLE_COLLECTION
int main(void) {
  printf("[refcount_stack_outparam] ALASKA_ENABLE_CYCLE_COLLECTION is off; skipping.\n");
  return 0;
}
#else

struct node {
  struct node *child;
  long val;
};

struct pair {
  struct node *a, *b, *c, *d;
};

struct node *volatile g_parent;
struct node *volatile g_other;
struct pair *volatile g_pair;

// Fill this frame with copies of the child handle; they stay on the stack after it returns.
__attribute__((noinline)) void plant(void) {
  void *volatile slots[64];
  for (int i = 0; i < 64; i++) slots[i] = g_parent->child;
}

// Wipe the stale copies, so only the heap reference keeps the child.
__attribute__((noinline)) void scrub(void) {
  void *volatile slots[1024];
  for (int i = 0; i < 1024; i++) slots[i] = 0;
}

__attribute__((noinline)) void get(struct node **out) { *out = g_other; }

__attribute__((noinline)) void get_pair(struct pair *out) { *out = *g_pair; }

// The locals are uninitialised and sit where plant's slots were.
__attribute__((noinline)) long use(void) {
  struct node *local;
  get(&local);
  return local->val;
}

__attribute__((noinline)) long use_pair(void) {
  struct pair local;
  get_pair(&local);
  return local.a->val;
}

__attribute__((noinline)) void setup(void) {
  struct node *parent = (struct node *)calloc(1, sizeof(*parent));
  g_parent = parent;
  parent->child = (struct node *)calloc(1, sizeof(struct node));
  parent->child->val = 42;
  g_other = (struct node *)calloc(1, sizeof(struct node));
  g_other->val = 7;
  struct pair *p = (struct pair *)calloc(1, sizeof(*p));
  struct node *volatile *f = (struct node *volatile *)p;  // pointer stores, not one vector store
  for (int i = 0; i < 4; i++) f[i] = g_other;
  g_pair = p;
}

// Fresh allocations, each with its own value: a freed child's handle can go to one.
__attribute__((noinline)) void churn(void) {
  for (int i = 0; i < 256; i++) {
    struct node *n = (struct node *)malloc(sizeof(struct node));
    n->child = NULL;
    n->val = 1000 + i;
    g_parent->child->child = n;
  }
}

static int check(const char *what, long v) {
  int bad = 0;
  alaska_collect_cycles();  // a deferred-RC build applies the logged changes
  unsigned long c = alaska_get_refcount(g_parent->child);
  unsigned long o = alaska_get_refcount(g_other);
  if (c != 1) {
    fprintf(stderr, "[refcount_stack_outparam] FAIL: %s: child stored once, count %lu\n", what, c);
    bad++;
  }
  if (o != 5) {  // g_other is stored in a global and in g_pair's four fields
    fprintf(stderr, "[refcount_stack_outparam] FAIL: %s: other stored 5 times, count %lu\n", what, o);
    bad++;
  }
  if (v != 7) bad++;
  scrub();
  alaska_collect_cycles();
  churn();
  if (g_parent->child->val != 42) {
    fprintf(stderr, "[refcount_stack_outparam] FAIL: %s: child freed while referenced\n", what);
    bad++;
  }
  return bad;
}

int main(void) {
  setup();
  int bad = 0;
  plant();
  bad += check("pointer out-parameter", use());
  plant();
  bad += check("struct out-parameter", use_pair());
  if (bad) return 1;
  printf("[refcount_stack_outparam] PASS\n");
  return 0;
}
#endif
