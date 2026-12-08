// Input to refcount_copy_ir.sh: one byte copy between heap objects.
#include <stdlib.h>
#include <string.h>

volatile long bytes = 64;
void **keep;

__attribute__((noinline)) void copy(void **d, void **s, long n) { memcpy(d, s, n); }

int main(void) {
  void **a = malloc(512), **b = malloc(512);
  a[0] = malloc(8);
  copy(b, a, bytes);
  keep = b;
  return 0;
}
