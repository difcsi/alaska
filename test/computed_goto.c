// A loop whose latch is a computed goto: the backedge leaves an indirectbr,
// which place-safepoints cannot split, so the poll goes in the latch. The
// loop must still run to the right answer. (A volatile table keeps the
// indirectbr from folding into a conditional branch.)
#include <stdio.h>

__attribute__((noinline)) long run(long n) {
  static void *volatile next[] = {&&loop, &&done};
  long acc = 0;
loop:
  acc += n;
  goto *next[--n == 0];
done:
  return acc;
}

int main(int argc, char **argv) {
  long n = 1000000 + argc - 1;
  long acc = run(n);
  if (acc != n * (n + 1) / 2) {
    printf("computed goto: got %ld, want %ld\n", acc, n * (n + 1) / 2);
    return 1;
  }
  return 0;
}
