// Input to refcount_elide_ir.sh: integer stores into the heap whose barriers may be
// elided, and near misses whose barriers must stay.
#include <stdint.h>

struct c {
  long n;
  long m;
};

void touch(void);

// Same-slot updates: the stored value is the slot's own old value moved by a small
// add/sub or a low-bit and/or/xor.
__attribute__((noinline)) void rmw_inc(struct c *x) { x->n++; }
__attribute__((noinline)) void rmw_add(struct c *x) { x->n -= 1000; }
__attribute__((noinline)) void rmw_flags(struct c *x) { x->n = (x->n | 4) & ~1L; }
__attribute__((noinline)) void rmw_tag(uintptr_t *w) { *w ^= 1; }
__attribute__((noinline)) void rmw_vec(long *a, long n) {
  for (long i = 0; i < n; i++) a[i] += 5;
}

// Same-slot near misses: arithmetic that can make a handle's bits out of a non-handle
// (an in-place PRNG or hash state), or move bits 29 and up.
struct rng {
  unsigned long s;
};
__attribute__((noinline)) void rmw_lcg(struct rng *r) {
  r->s = r->s * 6364136223846793005UL + 1442695040888963407UL;
}
__attribute__((noinline)) void rmw_mul(long *a, long n) {
  for (long i = 0; i < n; i++) a[i] = a[i] * 3 + 7;
}
__attribute__((noinline)) void rmw_xor_big(uintptr_t *w) { *w ^= 1UL << 40; }
__attribute__((noinline)) void rmw_add_big(struct c *x) { x->n += 1L << 40; }
__attribute__((noinline)) void rmw_and_big(uintptr_t *w) { *w &= ~(7UL << 29); }
__attribute__((noinline)) void rmw_shift(struct c *x) { x->n <<= 1; }
// Clearing a handle held in the slot must dec it: an and with a low mask, a select to 0.
__attribute__((noinline)) void rmw_and_low(uintptr_t *w) { *w &= 7; }
__attribute__((noinline)) void rmw_sel(uintptr_t *w, int c) { *w = c ? *w : 0; }
// i32 lanes: a 64-bit word's high half is a lane's low bits; rule A as without the chain.
__attribute__((noinline)) void rmw_vec32(int *a, long n) {
  for (long i = 0; i < n; i++) a[i] += 5;
}

// A table of loop counters times a constant (a multiplicative hash): some words may
// name live handles, so it stays counted.
__attribute__((noinline)) void table(unsigned long *a, long n) {
  for (long i = 0; i < n; i++) a[i] = (unsigned long)i * 0x9E3779B97F4A7C15UL;
}

// Constants: bit 63 set and bits 29-31 clear can name a live handle (counted); bit 30
// set cannot (could_be_aligned_handle rejects it).
__attribute__((noinline)) void const_handle_shape(unsigned long *p) { *p = 0x8000000500000000UL; }
__attribute__((noinline)) void const_bit30(unsigned long *p) { *p = 0x8000000540000000UL; }

// A pseudo-random fill from a constant seed: some words may name live handles.
__attribute__((noinline)) void prng_fill(unsigned long *a, long n) {
  unsigned long s = 88172645463325252UL;
  for (long i = 0; i < n; i++) {
    s ^= s << 13;
    s ^= s >> 7;
    s ^= s << 17;
    a[i] = s;
  }
}

// Near misses.
__attribute__((noinline)) void other_slot(struct c *x, struct c *y) { x->n = y->n + 1; }
__attribute__((noinline)) void mixed(long *a, long n, long k) {
  for (long i = 0; i < n; i++) a[i] = a[i] * 3 + k;
}
__attribute__((noinline)) void tagged(uintptr_t *d, void *p) { *d = (uintptr_t)p | 1; }
__attribute__((noinline)) void call_between(struct c *x) {
  long v = x->n;
  touch();
  x->n = v + 1;
}
__attribute__((noinline)) void store_between(struct c *x, struct c *y) {
  long v = x->n;
  y->n = 5;
  x->n = v + 1;
}
__attribute__((noinline)) void table_arg(long *a, long n, long b) {
  for (long i = 0; i < n; i++) a[i] = i + b;
}
