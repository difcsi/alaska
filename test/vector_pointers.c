// Gathers and scatters on objects behind handles (vector_pointers.ll): each lane's address is
// translated. They used to fault on the handles, which translation did not follow into a
// vector of pointers.

#include <alaska.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void gather(long *out, long *a, long *idx);
void gather_masked(long *out, long *a, long *idx);
void gather_loaded(long *out, void **nodes);
void gather_vp(long *out, long *a, long *idx, int n);
void scatter(long *a, long *idx, long *in);
void scatter_vp(long *a, long *idx, long *in, int n);

static int bad = 0;

static void check(const char *what, const long *got, const long *want, int n) {
  for (int i = 0; i < n; i++)
    if (got[i] != want[i]) {
      fprintf(stderr, "[vector_pointers] FAIL: %s: [%d] is %ld, not %ld\n", what, i, got[i], want[i]);
      bad = 1;
    }
}

int main(void) {
  long *a = halloc(8 * sizeof(long)), *idx = halloc(4 * sizeof(long)), *in = halloc(4 * sizeof(long));
  long *out = halloc(4 * sizeof(long));
  void **nodes = halloc(4 * sizeof(void *));
  for (int i = 0; i < 8; i++) a[i] = 100 + i;
  for (int i = 0; i < 4; i++) {
    long *n = halloc(2 * sizeof(long));
    n[0] = i;
    n[1] = 200 + i;
    nodes[i] = n;
  }

  memcpy(idx, (long[]){7, 0, 3, 0}, 4 * sizeof(long));
  gather(out, a, idx);
  check("gather", out, (long[]){107, 100, 103, 100}, 4);
  gather_masked(out, a, idx);
  check("masked gather", out, (long[]){-1, 100, 103, 100}, 4);
  gather_loaded(out, nodes);
  check("gather through loaded pointers", out, (long[]){200, 201, 202, 203}, 4);
  gather_vp(out, a, idx, 3);
  check("vp gather", out, (long[]){107, 100, 103, 0}, 4);

  memcpy(in, (long[]){1, 2, 0, 4}, 4 * sizeof(long));
  scatter(a, idx, in);
  check("scatter", a, (long[]){4, 101, 102, 103, 104, 105, 106, 1}, 8);
  memcpy(in, (long[]){5, 6, 7, 8}, 4 * sizeof(long));
  scatter_vp(a, idx, in, 3);
  check("vp scatter", a, (long[]){6, 101, 102, 7, 104, 105, 106, 5}, 8);

  if (!bad) printf("[vector_pointers] PASS\n");
  return bad;
}
