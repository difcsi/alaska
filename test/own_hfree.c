// A program may name its own symbols after the old allocator entry points: only the
// runtime's alaska_* names are reserved, so these must neither be called by the
// compiler's passes nor make alaska refuse the program.
static int hfree;
int halloc(int x) { return x + 1; }

int main(void) { return halloc(hfree) != 1; }
