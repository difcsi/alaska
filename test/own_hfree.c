// A program may name its own symbols after the old allocator entry points: only the
// runtime's alaska_* names are reserved, so these must neither be called by the
// compiler's passes nor make alaska refuse the program.
static int hfree;
int halloc(int x) { return x + 1; }

// Takes the address of a local, which --stack-promote moves to the heap: the pass
// must allocate and free it with the runtime's functions, not the two above.
__attribute__((noinline)) void clear(int *p) { *p = 0; }

int main(void) {
  int zero;
  clear(&zero);
  return halloc(hfree + zero) != 1;
}
