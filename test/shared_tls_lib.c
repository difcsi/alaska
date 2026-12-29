// The library of the shared-tls test, with a thread-local variable of each kind.
static __thread long own = 1;
__attribute__((visibility("hidden"))) __thread long hidden;
extern __thread long in_main;
// Too large for the static TLS block, where a dlopen has little room.
__thread long exported[1 << 15];

// Counts this thread's calls in each variable, and in *p.
long shared_tls_bump(long *p) {
  *p += 1;
  exported[*p] = ++hidden;
  return own++ + ++in_main + exported[*p];
}
