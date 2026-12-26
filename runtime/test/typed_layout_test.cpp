// The typed free's pointer bitmap of a uniqtype, and the walk over an object by it.
// Uniqtypes are made by hand here, as liballocs lays them out.

#include <gtest/gtest.h>
#include <limits.h>
#include <string.h>
#include <vector>
#include <uniqtype-defs.h>
#include <alaska/typed_layout.h>

namespace {
  // Every uniqtype made here: kept for the whole run, as liballocs' are.
  std::vector<std::vector<uint64_t>> pool;

  struct uniqtype *make(unsigned size, unsigned nrel) {
    size_t bytes = sizeof(struct uniqtype) + nrel * sizeof(struct uniqtype_rel_info);
    pool.emplace_back((bytes + 7) / 8, 0);
    auto *u = (struct uniqtype *)pool.back().data();
    u->pos_maxoff = size;
    return u;
  }

  struct uniqtype *base(unsigned size) {
    auto *u = make(size, 1);
    u->un.base.kind = BASE;
    u->un.base.enc = 0x5;
    return u;
  }

  struct uniqtype *ptr() {
    auto *u = make(8, 2);
    u->un.address.kind = ADDRESS;
    u->un.address.indir_level = 1;
    return u;
  }

  struct uniqtype *array(struct uniqtype *elem, unsigned n) {
    bool unbounded = n == UNIQTYPE_ARRAY_LENGTH_UNBOUNDED;
    auto *u = make(unbounded ? UINT_MAX : n * elem->pos_maxoff, 1);
    u->un.array.is_array = 1;
    u->un.array.nelems = n;
    u->related[0].un.t.ptr = elem;
    return u;
  }

  struct memb {
    struct uniqtype *t;
    unsigned long off;
  };

  struct uniqtype *composite(unsigned size, std::vector<memb> ms, bool is_union = false) {
    auto *u = make(size, ms.size() + 1);
    u->un.composite.kind = COMPOSITE;
    u->un.composite.nmemb = ms.size();
    u->un.composite.not_simultaneous = is_union;
    for (size_t i = 0; i < ms.size(); i++) {
      u->related[i].un.memb.ptr = ms[i].t;
      u->related[i].un.memb.off = ms[i].off;
    }
    return u;
  }

  // T[], as liballocs gives malloc(n * sizeof (T)).
  struct uniqtype *many(struct uniqtype *t) { return array(t, UNIQTYPE_ARRAY_LENGTH_UNBOUNDED); }

  struct alaska_type_layout build(const struct uniqtype *t, int is_sum = 0) {
    struct alaska_type_layout l;
    memset(&l, 0, sizeof l);
    EXPECT_EQ(alaska_type_layout_build(t, is_sum, &l), 0);
    return l;
  }

  // { void *p; long l; }
  struct uniqtype *pointer_and_long() { return composite(16, {{ptr(), 0}, {base(8), 8}}); }

  struct uniqtype *pointer = ptr();

  // { void *p; long n; void *tail[]; }
  struct uniqtype *flexible() {
    return composite(UINT_MAX, {{ptr(), 0}, {base(8), 8}, {array(ptr(), UNIQTYPE_ARRAY_LENGTH_UNBOUNDED), 16}});
  }

  std::vector<size_t> walk(const struct alaska_type_layout &l, size_t object_bytes) {
    std::vector<size_t> words;
    alaska::for_each_pointer_word(l, object_bytes, [&](size_t w) { words.push_back(w); });
    return words;
  }
}  // namespace


TEST(TypedLayout, PointerAndLong) {
  auto l = build(pointer_and_long());
  EXPECT_EQ(l.elem_bytes, 16u);
  EXPECT_EQ(l.elem_map[0], 0b01u);
  EXPECT_TRUE(l.elem_has_pointers);
  EXPECT_EQ(l.tail_elem_bytes, 0u);
}

TEST(TypedLayout, NoPointers) {
  // { long a[70]; char c[8]; }, over the inline map, and { void *p; char tail[]; }: their
  // maps mark nothing, so no walk reads them.
  auto l = build(many(composite(568, {{array(base(8), 70), 0}, {array(base(1), 8), 560}})));
  EXPECT_EQ(l.elem_bytes, 568u);
  EXPECT_NE(l.elem_map, &l.elem_inline);
  EXPECT_FALSE(l.elem_has_pointers);
  EXPECT_EQ(walk(l, 568 * 2), (std::vector<size_t>{}));
  auto f = build(composite(UINT_MAX, {{ptr(), 0}, {array(base(1), UNIQTYPE_ARRAY_LENGTH_UNBOUNDED), 8}}));
  EXPECT_TRUE(f.elem_has_pointers);
  EXPECT_FALSE(f.tail_has_pointers);
  EXPECT_EQ(walk(f, 8 + 64), (std::vector<size_t>{0}));
}

TEST(TypedLayout, Nested) {
  // { long a; struct { void *q; void *r; } s; }
  auto *s = composite(16, {{ptr(), 0}, {ptr(), 8}});
  auto l = build(composite(24, {{base(8), 0}, {s, 8}}));
  EXPECT_EQ(l.elem_bytes, 24u);
  EXPECT_EQ(l.elem_map[0], 0b110u);
}

TEST(TypedLayout, UnionMixed) {
  auto l = build(composite(8, {{ptr(), 0}, {base(8), 0}}, true));
  EXPECT_EQ(l.elem_bytes, 8u);
  EXPECT_EQ(l.elem_map[0], 0b0u);
}

TEST(TypedLayout, UnionPointers) {
  auto l = build(composite(8, {{ptr(), 0}, {ptr(), 0}}, true));
  EXPECT_EQ(l.elem_bytes, 8u);
  EXPECT_EQ(l.elem_map[0], 0b1u);
}

TEST(TypedLayout, ArrayMember) {
  // { long a[2]; void *b[2]; }
  auto l = build(composite(32, {{array(base(8), 2), 0}, {array(ptr(), 2), 16}}));
  EXPECT_EQ(l.elem_bytes, 32u);
  EXPECT_EQ(l.elem_map[0], 0b1100u);
}

TEST(TypedLayout, Packed) {
  // __attribute__((packed)) { int i; void *p; }
  auto l = build(composite(12, {{base(4), 0}, {ptr(), 4}}));
  EXPECT_EQ(l.elem_bytes, 12u);
  EXPECT_EQ(l.elem_map[0], 0b0u);
}

TEST(TypedLayout, Flexible) {
  auto l = build(flexible());
  EXPECT_EQ(l.elem_bytes, 16u);
  EXPECT_EQ(l.elem_map[0], 0b01u);
  EXPECT_EQ(l.tail_elem_bytes, 8u);
  ASSERT_NE(l.tail_map, nullptr);
  EXPECT_EQ(l.tail_map[0], 0b1u);
  EXPECT_TRUE(l.elem_has_pointers);
  EXPECT_TRUE(l.tail_has_pointers);
}

TEST(TypedLayout, Large) {
  // { long a[70]; void *p; long b[9]; }: 80 words, over the inline map's 64.
  auto l = build(composite(640, {{array(base(8), 70), 0}, {ptr(), 560}, {array(base(8), 9), 568}}));
  EXPECT_EQ(l.elem_bytes, 640u);
  EXPECT_NE(l.elem_map, &l.elem_inline);
  EXPECT_EQ(l.elem_map[0], 0u);
  EXPECT_EQ(l.elem_map[1], 1u << (70 - 64));
}

TEST(TypedLayout, UnionPadding) {
  // union { void *p[2]; struct { char c; __int128 x; } s; }: s's padding is word 1.
  auto *s = composite(32, {{base(1), 0}, {base(16), 16}});
  auto l = build(composite(32, {{array(ptr(), 2), 0}, {s, 0}}, true));
  EXPECT_EQ(l.elem_bytes, 32u);
  EXPECT_EQ(l.elem_map[0], 0b0u);
}

TEST(TypedLayout, UnionNested) {
  // union { void *p; struct { long a; } s; }
  auto l = build(composite(8, {{ptr(), 0}, {composite(8, {{base(8), 0}}), 0}}, true));
  EXPECT_EQ(l.elem_bytes, 8u);
  EXPECT_EQ(l.elem_map[0], 0b0u);
}

TEST(TypedLayout, UnionZeroLengthArray) {
  // union { long x; void *p[0]; }: no flexible tail, and the long's word is no pointer.
  auto l = build(composite(8, {{base(8), 0}, {array(ptr(), 0), 0}}, true));
  EXPECT_EQ(l.elem_bytes, 8u);
  EXPECT_EQ(l.tail_elem_bytes, 0u);
  EXPECT_EQ(l.elem_map[0], 0b0u);
  EXPECT_EQ(walk(l, 8), (std::vector<size_t>{}));
}

TEST(TypedLayout, Uninterpretable) {
  struct alaska_type_layout l;
  // A composite containing itself.
  auto *cyc = composite(16, {{ptr(), 0}, {nullptr, 8}});
  cyc->related[1].un.memb.ptr = cyc;
  EXPECT_EQ(alaska_type_layout_build(cyc, 0, &l), -1);
  EXPECT_EQ(l.elem_bytes, 0u);
  // Unbounded, with no unbounded trailing array.
  EXPECT_EQ(alaska_type_layout_build(composite(UINT_MAX, {{ptr(), 0}, {base(8), 8}}), 0, &l), -1);
  // A kind there is none of.
  auto *odd = base(8);
  odd->un.info.kind = 0xe;
  EXPECT_EQ(alaska_type_layout_build(composite(16, {{ptr(), 0}, {odd, 8}}), 0, &l), -1);
  // An array of structs that end in a flexible array.
  EXPECT_EQ(alaska_type_layout_build(many(flexible()), 0, &l), -1);
}

TEST(TypedLayout, Uninterpreted) {
  // allocscc's type of what it cannot tell, and a char's, of its size.
  auto *byte = base(1);
  byte->un.base.enc = 0;
  struct alaska_type_layout l;
  EXPECT_EQ(alaska_type_layout_build(many(byte), 0, &l), -1);
  EXPECT_EQ(alaska_type_layout_build(byte, 0, &l), -1);
  auto c = build(many(base(1)));
  EXPECT_EQ(c.elem_bytes, 1u);
  EXPECT_FALSE(c.elem_has_pointers);
}

TEST(TypedLayout, SumOfSizes) {
  // n * sizeof (long) + n * sizeof (void *), either way round, sizeof (T) + n * sizeof (void *),
  // and one more: the object may hold them in another order.
  struct alaska_type_layout l;
  auto *longs = composite(UINT_MAX, {{base(8), 0}, {many(ptr()), 8}});
  auto *ptrs = composite(UINT_MAX, {{ptr(), 0}, {many(base(8)), 8}});
  auto *hdr = composite(UINT_MAX, {{pointer_and_long(), 0}, {many(ptr()), 16}});
  auto *three = composite(24, {{base(8), 0}, {ptr(), 8}, {base(8), 16}});
  for (auto *t : {longs, ptrs, hdr, three}) {
    EXPECT_EQ(alaska_type_layout_build(t, 1, &l), -1);
    EXPECT_EQ(l.elem_bytes, 0u);
  }
  // No pointer in any order.
  auto n = build(composite(UINT_MAX, {{base(8), 0}, {many(base(4)), 8}}), 1);
  EXPECT_EQ(walk(n, 8 + 64), (std::vector<size_t>{}));
}

TEST(TypedLayout, SumFlexible) {
  // sizeof (T) + n * sizeof (void *), T ending in a void *[], [0] or [2]: T, however far it goes.
  auto of = [](struct uniqtype *t) { return composite(UINT_MAX, {{t, 0}, {many(pointer), 16}}); };
  for (auto *t : {composite(UINT_MAX, {{base(8), 0}, {ptr(), 8}, {many(pointer), 16}}),
           composite(16, {{base(8), 0}, {ptr(), 8}, {array(pointer, 0), 16}}),
           composite(32, {{base(8), 0}, {ptr(), 8}, {array(pointer, 2), 16}})}) {
    auto l = build(of(t), 1);
    EXPECT_EQ(l.elem_bytes, 16u);
    EXPECT_EQ(l.tail_elem_bytes, 8u);
    EXPECT_EQ(walk(l, 16 + 32), (std::vector<size_t>{1, 2, 3, 4, 5}));
  }
  // Its array is of something else.
  struct alaska_type_layout l;
  auto *other = composite(UINT_MAX, {{ptr(), 0}, {many(base(8)), 8}});
  EXPECT_EQ(alaska_type_layout_build(of(other), 1, &l), -1);
}

TEST(TypedLayout, WalkRepeats) {
  auto l = build(many(pointer_and_long()));
  EXPECT_EQ(walk(l, 48), (std::vector<size_t>{0, 2, 4}));
}

TEST(TypedLayout, WalkOnce) {
  // offsetof (T, m) + n is one T, though it is a multiple of T's size.
  auto l = build(pointer_and_long());
  EXPECT_EQ(walk(l, 48), (std::vector<size_t>{0}));
  // { void *p; long n; char data[8]; } + 24.
  auto d = build(composite(24, {{ptr(), 0}, {base(8), 8}, {array(base(1), 8), 16}}));
  EXPECT_EQ(walk(d, 24 * 2), (std::vector<size_t>{0}));
  // { void *tail[]; } is all array.
  auto t = build(composite(UINT_MAX, {{many(ptr()), 0}}));
  EXPECT_EQ(walk(t, 24), (std::vector<size_t>{0, 1, 2}));
}

TEST(TypedLayout, WalkCharTail) {
  auto l = build(many(pointer_and_long()));
  EXPECT_EQ(walk(l, 21), (std::vector<size_t>{0}));
}

TEST(TypedLayout, WalkZeroLengthTail) {
  // { void *p; long n; void *tail[0]; }
  auto l = build(composite(16, {{ptr(), 0}, {base(8), 8}, {array(ptr(), 0), 16}}));
  EXPECT_EQ(l.elem_bytes, 16u);
  EXPECT_EQ(l.tail_elem_bytes, 8u);
  EXPECT_EQ(walk(l, 16 + 24), (std::vector<size_t>{0, 2, 3, 4}));
}

TEST(TypedLayout, WalkFlexible) {
  auto l = build(flexible());
  EXPECT_EQ(walk(l, 16 + 24), (std::vector<size_t>{0, 2, 3, 4}));
}

TEST(TypedLayout, WalkRange) {
  // Each [lo, hi) walks the whole walk's words in it: repeated, one alone, char tail, packed (an
  // element off the word grid), flexible, over the inline map.
  std::vector<std::pair<struct uniqtype *, size_t>> cases = {
      {many(pointer_and_long()), 48},
      {pointer_and_long(), 48},
      {many(pointer_and_long()), 21},
      {many(composite(12, {{ptr(), 0}, {base(4), 8}})), 12 * 9},
      {flexible(), 16 + 40},
      {many(composite(640, {{array(base(8), 70), 0}, {ptr(), 560}, {array(base(8), 9), 568}})), 640 * 3},
  };
  for (auto &[t, bytes] : cases) {
    // Built in place: a layout's map may be its own inline word.
    auto l = build(t);
    auto whole = walk(l, bytes);
    for (size_t lo = 0; lo <= bytes / 8 + 1; lo++)
      for (size_t hi = lo; hi <= bytes / 8 + 2; hi++) {
        std::vector<size_t> want, got;
        for (size_t w : whole)
          if (w >= lo && w < hi) want.push_back(w);
        alaska::for_each_pointer_word(l, bytes, lo, hi, [&](size_t w) { got.push_back(w); });
        EXPECT_EQ(got, want) << "bytes " << bytes << " [" << lo << ", " << hi << ")";
      }
  }
}
