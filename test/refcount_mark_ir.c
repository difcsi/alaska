// Input to refcount_mark_ir.sh: pointer copies -O3 turns into stores no later pass
// could tell from integer ones.
#include <stdlib.h>
#include <string.h>

struct box {
  void *p;
};

// Vectorised: `store <N x ptr>`.
__attribute__((noinline)) void copy_loop(void **d, void **s, long n) {
  for (long i = 0; i < n; i++) d[i] = s[i];
}

// A memcpy with !tbaa.struct before -O3, `store i64` after.
__attribute__((noinline)) void box_copy(struct box *d, struct box *s) { *d = *s; }

// A byte copy of unknown contents.
__attribute__((noinline)) void bytes_copy(void *d, void *s, long n) { memcpy(d, s, n); }

// A store the optimizer would drop before the free: its marker, after it, keeps it
// (else the marker's dec and dec-on-free's both dec the old value).
__attribute__((noinline)) void clear_free(struct box *b) {
  b->p = 0;
  free(b);
}
