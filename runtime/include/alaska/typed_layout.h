/*
 * This file is part of the Alaska Handle-Based Memory Management System
 *
 * The typed free (ALASKA_REFCOUNT_FREE=typed): which 8-byte words of an object its
 * liballocs type (uniqtype) marks as pointers, and the walk over an object by them.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <alaska/liballocs_allocator.h>

#ifdef __cplusplus
extern "C" {
#endif

struct uniqtype;

// One bit per 8-byte word, word 0 the low bit of map[0]. A map of up to 64 words is
// the entry's own *_inline, so an entry is built in place and never copied.
struct alaska_type_layout {
  uint32_t elem_bytes;        /* 0: untyped */
  uint32_t tail_elem_bytes;   /* flexible trailing array's element; 0: none */
  const uint64_t *elem_map;   /* one bit per 8-byte word of the element (fixed part) */
  const uint64_t *tail_map;   /* the same for the tail element; NULL if none */
  uint64_t elem_inline, tail_inline; /* storage when the map fits in 64 words */
  uint8_t elem_has_pointers, tail_has_pointers; /* a map marks anything: a char array walks nothing */
  uint8_t is_array;           /* the element repeats; else there is one, and what follows is unknown */
};

// 0, or -1: untyped (out->elem_bytes 0). is_sum: `t` is the struct allocscc makes up for a size
// that adds sizeofs. Allocates (libalaska's internal heap) for a map over 64 words, never freed:
// not in the barrier.
int alaska_type_layout_build(const struct uniqtype *t, int is_sum, struct alaska_type_layout *out);

#ifdef __cplusplus
}

namespace alaska {
  // f(word index) for each marked word in [lo, hi) of an object of object_bytes, by its
  // layout: an array's element repeated when object_bytes is a whole multiple of it, else the
  // first element only; with a flexible tail, the fixed part, then the tail element repeated to
  // the end. Never a word past object_bytes, nor one not 8-aligned. Visits only the elements and
  // map words the range covers, so it costs the range, not the object. No allocation, no lock.
  template <typename F>
  void for_each_pointer_word(const alaska_type_layout &l, size_t object_bytes, size_t lo, size_t hi, F f) {
    if (hi > object_bytes / 8) hi = object_bytes / 8;
    if (lo >= hi) return;
    size_t from = lo * 8, to = hi * 8;
    // The marked words of one element of `bytes` (map) at byte `at`, in [from, to): map bits
    // [b0, b1), those whose byte at + bit * 8 is in range.
    auto each = [&](const uint64_t *map, size_t bytes, size_t at) {
      size_t b0 = from > at ? (from - at + 7) / 8 : 0, b1 = (to - at + 7) / 8;
      if (b1 > (bytes + 7) / 8) b1 = (bytes + 7) / 8;
      for (size_t i = b0 / 64; i * 64 < b1; i++) {
        uint64_t m = map[i];
        if (i * 64 < b0) m &= ~0ULL << (b0 - i * 64);
        if (b1 - i * 64 < 64) m &= (1ULL << (b1 - i * 64)) - 1;
        for (; m; m &= m - 1) {
          size_t off = at + (i * 64 + __builtin_ctzll(m)) * 8;
          if (!(off & 7)) f(off / 8);
        }
      }
    };
    size_t eb = l.elem_bytes;
    if (eb == 0) return;
    if (l.tail_elem_bytes == 0) {
      size_t n = l.is_array && object_bytes % eb == 0 ? object_bytes / eb : 1;
      if (!l.elem_has_pointers) return;
      for (size_t r = from / eb; r < n && r * eb < to; r++) each(l.elem_map, eb, r * eb);
      return;
    }
    if (from < eb && l.elem_has_pointers) each(l.elem_map, eb, 0);
    size_t tb = l.tail_elem_bytes;
    if (!l.tail_has_pointers) return;
    for (size_t at = from > eb ? eb + (from - eb) / tb * tb : eb; at < to; at += tb) each(l.tail_map, tb, at);
  }

  // The same over the whole object.
  template <typename F>
  void for_each_pointer_word(const alaska_type_layout &l, size_t object_bytes, F f) {
    for_each_pointer_word(l, object_bytes, 0, object_bytes / 8, f);
  }

  // The walk leaves the words after a T that is neither an array nor ends in a flexible one, those
  // of an offsetof (T, m) + n: nothing says what they are. Warns, once, if held(word index) of one
  // of them in [lo, hi): a live handle, which leaks if a store counted it.
  template <typename F>
  void warn_past_type(const alaska_type_layout &l, size_t object_bytes, size_t lo, size_t hi, F held) {
    static int said;
    if (l.elem_bytes == 0 || l.tail_elem_bytes != 0 || __atomic_load_n(&said, __ATOMIC_RELAXED)) return;
    if (l.is_array && object_bytes % l.elem_bytes == 0) return;
    if (lo < (l.elem_bytes + 7) / 8) lo = (l.elem_bytes + 7) / 8;
    if (hi > object_bytes / 8) hi = object_bytes / 8;
    while (lo < hi && !held(lo)) lo++;
    if (lo >= hi) return;
    __atomic_store_n(&said, 1, __ATOMIC_RELAXED);
    if (&alaska_typed_past_type) alaska_typed_past_type();
  }
}  // namespace alaska
#endif
