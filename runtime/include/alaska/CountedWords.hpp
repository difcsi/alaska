#pragma once

#include <stddef.h>
#include <stdint.h>
#include <alaska/utils.h>

// ALASKA_REFCOUNT_FREE=counted: a bit per word of the heap, set when the store barrier counts a
// handle stored there. A free, a shrinking hrealloc and the cycle collector take only the marked
// words for references. An object's bits are right from where it is placed: allocation clears
// them, a move takes them along. Huge objects are outside the heap, and have none.

#ifndef HEAP_SIZE_SHIFT_FACTOR
#define HEAP_SIZE_SHIFT_FACTOR 33
#endif

#if ALASKA_REFCOUNT_COUNTED
// The bits follow the heap. No address is in the heap until there is one.
extern "C" uintptr_t alaska_counted_heap;

namespace alaska::counted {
  static constexpr uint64_t heap_bytes = 1UL << HEAP_SIZE_SHIFT_FACTOR;
  static constexpr uint64_t map_bytes = heap_bytes / 64;

  static ALASKA_INLINE bool in_heap(const void *p) { return (uintptr_t)p - alaska_counted_heap < heap_bytes; }
  static ALASKA_INLINE uint64_t *map(void) { return (uint64_t *)(alaska_counted_heap + heap_bytes); }

  // Which word of the heap `slot` is; no_word and up if none, or off the 8-byte grid (whose low
  // bits the rotation puts on top).
  static constexpr uint64_t no_word = heap_bytes / 8;
  static ALASKA_INLINE uint64_t word_of(const void *slot) {
    uint64_t off = (uintptr_t)slot - alaska_counted_heap;
    return off >> 3 | off << 61;
  }
  static ALASKA_INLINE void mark_word(uint64_t at) {
    uint64_t *w = map() + at / 64, bit = 1UL << (at % 64);
    if (unlikely(!(__atomic_load_n(w, __ATOMIC_RELAXED) & bit))) __atomic_fetch_or(w, bit, __ATOMIC_RELAXED);
  }
  // Mark the words from `at` on whose bit in `bits` is on.
  static inline void mark_words(uint64_t at, uint64_t bits) {
    uint64_t *w = map() + at / 64;
    unsigned s = at % 64;
    uint64_t lo = bits << s, hi = s ? bits >> (64 - s) : 0;
    if (lo & ~__atomic_load_n(w, __ATOMIC_RELAXED)) __atomic_fetch_or(w, lo, __ATOMIC_RELAXED);
    if (hi && (hi & ~__atomic_load_n(w + 1, __ATOMIC_RELAXED))) __atomic_fetch_or(w + 1, hi, __ATOMIC_RELAXED);
  }
  static ALASKA_INLINE bool marked(uint64_t at) {
    return __atomic_load_n(map() + at / 64, __ATOMIC_RELAXED) >> (at % 64) & 1;
  }
  static ALASKA_INLINE void mark(void *slot) {
    uint64_t at = word_of(slot);
    if (at < no_word) mark_word(at);
  }

  // The bits of the `n` <= 64 words from word `at` of the heap on.
  static inline uint64_t get(uint64_t at, unsigned n) {
    uint64_t *w = map() + at / 64;
    unsigned s = at % 64;
    uint64_t bits = __atomic_load_n(w, __ATOMIC_RELAXED) >> s;
    if (s + n > 64) bits |= __atomic_load_n(w + 1, __ATOMIC_RELAXED) << (64 - s);
    return n == 64 ? bits : bits & ((1UL << n) - 1);
  }

  // The same within one word of the map, whose other bits are other objects'.
  static inline void put(uint64_t at, unsigned n, uint64_t bits) {
    uint64_t *w = map() + at / 64;
    unsigned s = at % 64;
    uint64_t mask = (n == 64 ? ~0UL : (1UL << n) - 1) << s;
    uint64_t was = __atomic_load_n(w, __ATOMIC_RELAXED) & mask;
    bits <<= s;
    if (was & ~bits) __atomic_fetch_and(w, ~(was & ~bits), __ATOMIC_RELAXED);
    if (bits & ~was) __atomic_fetch_or(w, bits & ~was, __ATOMIC_RELAXED);
  }

  // Set the bits of [dst, dst + bytes) to those of [src, src + bytes), or clear them. As memmove,
  // to a lower address if they overlap.
  static inline void copy(void *dst, const void *src, size_t bytes) {
    if (!in_heap(dst)) return;
    uint64_t d = ((uintptr_t)dst - alaska_counted_heap) / 8, end = d + bytes / 8;
    uint64_t s = ((uintptr_t)src - alaska_counted_heap) / 8;
    while (d < end) {
      uint64_t n = 64 - d % 64;
      if (n > end - d) n = end - d;
      put(d, n, src != nullptr ? get(s, n) : 0);
      d += n, s += n;
    }
  }
  static ALASKA_INLINE void clear(void *p, size_t bytes) {
    uint64_t at = word_of(p), n = bytes / 8;
    if (likely(at < no_word && at % 64 + n <= 64)) {
      put(at, n, 0);
    } else {
      copy(p, nullptr, bytes);
    }
  }

  static inline void swap(void *a, void *b, size_t bytes) {
    if (!in_heap(a)) return;
    uint64_t x = ((uintptr_t)a - alaska_counted_heap) / 8, y = ((uintptr_t)b - alaska_counted_heap) / 8;
    for (uint64_t i = 0; i < bytes / 8; i++) {
      uint64_t bits = get(x + i, 1);
      put(x + i, 1, get(y + i, 1));
      put(y + i, 1, bits);
    }
  }

  // f(word) for each word of words[from, n) that may hold a counted handle.
  template <typename F>
  static inline void each(void **words, size_t from, size_t n, F f) {
    if (unlikely(!in_heap(words))) {
      for (size_t i = from; i < n; i++) f(words[i]);
      return;
    }
    uint64_t at = ((uintptr_t)words - alaska_counted_heap) / 8;
    for (size_t i = from; i < n; i += 64) {
      for (uint64_t bits = get(at + i, n - i < 64 ? n - i : 64); bits != 0; bits &= bits - 1)
        f(words[i + __builtin_ctzl(bits)]);
    }
  }
}  // namespace alaska::counted
#else
namespace alaska::counted {
  static ALASKA_INLINE void mark(void *) {}
  static inline void copy(void *, const void *, size_t) {}
  static inline void clear(void *, size_t) {}
  static inline void swap(void *, void *, size_t) {}
  template <typename F>
  static inline void each(void **words, size_t from, size_t n, F f) {
    for (size_t i = from; i < n; i++) f(words[i]);
  }
}  // namespace alaska::counted
#endif
