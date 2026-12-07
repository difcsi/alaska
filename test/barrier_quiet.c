// Integration test: the barrier writes nothing to the program's stdout.
//
// The periodic barrier stops a thread with a signal, and patches the polls compiled code makes on
// loop back edges so that it stops at one. Here the loop's body is a long run of divisions with no
// poll in it, so the signal mostly lands away from a poll, while the program's own stdout goes to
// a file. After about 2 s the file must be empty.
#include <alaska.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#define D1 x = x / y + 977;
#define D4 D1 D1 D1 D1
#define D16 D4 D4 D4 D4
#define D64 D16 D16 D16 D16
#define D256 D64 D64 D64 D64
#define D1K D256 D256 D256 D256

int main(int argc, char **argv) {
  (void)argv;
  unsigned long *box = malloc(sizeof(unsigned long));  // the runtime's barrier thread starts here
  *box = 1000003 + argc;
  volatile unsigned long seed = *box;
  unsigned long x = seed, y = seed % 3 + 2, rounds = 0;

  fflush(stdout);
  int out = dup(1);
  FILE *f = tmpfile();
  if (out < 0 || f == NULL || dup2(fileno(f), 1) < 0) {
    perror("[barrier_quiet] redirecting stdout");
    return 1;
  }

  unsigned long t0 = alaska_timestamp();
  while (alaska_timestamp() - t0 < 2000UL * 1000 * 1000) {
    for (int k = 0; k < 64; k++) {
      D1K D1K D1K D1K D1K D1K D1K D1K
      x ^= (unsigned long)k << 20;
    }
    rounds++;
  }

  fflush(stdout);
  struct stat st;
  fstat(fileno(f), &st);
  dup2(out, 1);
  free(box);
  if (st.st_size != 0) {
    char buf[200] = {0};
    pread(fileno(f), buf, sizeof(buf) - 1, 0);
    printf("[barrier_quiet] FAIL: %ld bytes on stdout in %lu rounds (%lu), starting: %s\n",
           (long)st.st_size, rounds, x, buf);
    return 1;
  }
  printf("[barrier_quiet] PASS: nothing on stdout in %lu rounds (%lu)\n", rounds, x);
  return 0;
}
