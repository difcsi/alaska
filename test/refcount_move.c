// A reference moved from one heap slot to another -- the new one taken before the old one is
// dropped, as the store barriers do -- must never show a count below the references held. A
// deferred-RC build applies both at the barrier, every increment before any decrement; one
// that deferred only increments let the decrement land first, taking the count to 0 (or
// wrapping it) until the barrier. The count must then stay at 1 across barriers, and the last
// decrement reach it in time.
//
// Counts are driven through the public refcount API, as in refcount_collect.c. `h` stays in
// main's frame throughout, so the stack scan keeps it alive at 0.

#include <alaska.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if !ALASKA_ENABLE_REFCOUNT
int main(void) {
  printf("[refcount_move] ALASKA_ENABLE_REFCOUNT is off; skipping.\n");
  return 0;
}
#else

#define MOVES 100
#define DEADLINE_MS 5000
#define POLL_MS 20

static unsigned long now_ms(void) { return alaska_timestamp() / 1000000UL; }

// Wait for a deferred build's barrier to bring the count to `want` (at once when eager).
static unsigned long settle(void *h, unsigned long want) {
  unsigned long start = now_ms();
  unsigned long c;
  while ((c = alaska_get_refcount(h)) != want && now_ms() - start < DEADLINE_MS)
    usleep(POLL_MS * 1000);
  return c;
}

int main(void) {
  char *h = (char *)halloc(64);
  if (h == NULL) return 1;
  memset(h, 0x5a, 64);

  alaska_inc_refcount(h);  // its one heap reference
  unsigned long c = settle(h, 1);
  if (c != 1) {
    fprintf(stderr, "[refcount_move] FAIL: count %lu, not 1, with one reference\n", c);
    return 1;
  }

  for (int i = 0; i < MOVES; i++) {
    alaska_inc_refcount(h);  // the new slot
    alaska_dec_refcount(h);  // the old one
    c = alaska_get_refcount(h);
    if (c < 1 || c > 2) {
      fprintf(stderr, "[refcount_move] FAIL: move %d: count %lu with one reference held\n", i, c);
      return 1;
    }
  }

  // A few barriers: they apply the moves, which must cancel out.
  usleep(1000 * 1000);
  c = alaska_get_refcount(h);
  for (int i = 0; i < 64; i++) {
    if (h[i] != 0x5a) {
      fprintf(stderr, "[refcount_move] FAIL: the object was freed with a reference held\n");
      return 1;
    }
  }
  if (c != 1) {
    fprintf(stderr, "[refcount_move] FAIL: count %lu after the moves, not 1\n", c);
    return 1;
  }

  alaska_dec_refcount(h);  // the last reference
  c = settle(h, 0);
  if (c != 0) {
    fprintf(stderr, "[refcount_move] FAIL: count %lu after the last reference went\n", c);
    return 1;
  }

  printf("[refcount_move] PASS: %d moves, the count never below the references held\n", MOVES);
  return 0;
}

#endif  // ALASKA_ENABLE_REFCOUNT
