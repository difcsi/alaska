// localize_structure() on a binary tree: the walk's queue starts small and grows, so the tree
// (and the values in it) survive being relocated. The walk once sized the queue as 1 << 256.
#include <alaska.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#if !ALASKA_ENABLE_ANCHORAGE

int main(void) {
  printf("[localize_structure] ALASKA_ENABLE_ANCHORAGE is off; skipping.\n");
  return 0;
}

#else

typedef struct node {
  struct node *left, *right;
  long value;
} node_t;

static node_t *make(int depth, long *next) {
  if (depth == 0) return NULL;
  node_t *n = calloc(1, sizeof(*n));
  n->left = make(depth - 1, next);
  n->right = make(depth - 1, next);
  n->value = (*next)++;
  return n;
}

static long sum(node_t *n) { return n == NULL ? 0 : sum(n->left) + sum(n->right) + n->value; }

bool localize_structure(uint64_t ptr);

int main(void) {
  for (int trial = 0; trial < 3; trial++) {
    long next = 0;
    node_t *t = make(12, &next);
    long want = next * (next - 1) / 2;
    localize_structure((uint64_t)t);
    long got = sum(t);
    if (got != want) {
      fprintf(stderr, "[localize_structure] FAIL: sum %ld, want %ld\n", got, want);
      return 1;
    }
  }
  printf("[localize_structure] OK\n");
  return 0;
}

#endif
