#include <random>
#include <vector>
#include <gtest/gtest.h>
#include <alaska/CountedWords.hpp>
#include <alaska/Runtime.hpp>

#if ALASKA_REFCOUNT_COUNTED

namespace counted = alaska::counted;

// Every range operation against a plain array of bools, at every alignment.
TEST(CountedWordsTest, RangesMatchAModel) {
  alaska::PageManager pm;
  auto *heap = (void **)pm.get_start();
  constexpr size_t N = 700;
  std::vector<bool> model(N);
  std::mt19937 rng(1);
  auto pick = [&](size_t n) { return rng() % n; };
  for (int step = 0; step < 20000; step++) {
    size_t n = pick(200), a = pick(N - n), b = pick(N - n);
    switch (pick(5)) {
      case 0:
      case 1:
        counted::mark(heap + a);
        model[a] = true;
        break;
      case 2:
        counted::clear(heap + a, n * 8);
        for (size_t i = 0; i < n; i++) model[a + i] = false;
        break;
      case 3:
        if (b < a) std::swap(a, b);  // to a lower address, as compaction moves
        counted::copy(heap + a, heap + b, n * 8);
        for (size_t i = 0; i < n; i++) model[a + i] = model[b + i];
        break;
      case 4:
        if (a < b + n && b < a + n) break;
        counted::swap(heap + a, heap + b, n * 8);
        for (size_t i = 0; i < n; i++) {
          bool was = model[a + i];
          model[a + i] = model[b + i];
          model[b + i] = was;
        }
        break;
    }
    for (size_t i = 0; i < N; i++) ASSERT_EQ(counted::get(i, 1) != 0, model[i]) << "step " << step << " word " << i;
  }
}

TEST(CountedWordsTest, EachVisitsTheMarkedWordsFromTheFirstAsked) {
  alaska::PageManager pm;
  auto *words = (void **)pm.get_start() + 13;
  for (size_t i = 0; i < 300; i++) words[i] = (void *)i;
  for (size_t i : {0, 5, 63, 64, 130, 299}) counted::mark(words + i);
  counted::mark(words - 1);
  counted::mark(words + 300);
  std::vector<size_t> seen;
  counted::each(words, 5, 300, [&](void *w) { seen.push_back((size_t)w); });
  ASSERT_EQ(seen, (std::vector<size_t>{5, 63, 64, 130, 299}));
}

// A word outside the heap, and one off the grid, are left alone.
TEST(CountedWordsTest, OnlyWordsOfTheHeapAreMarked) {
  alaska::PageManager pm;
  void *local = nullptr;
  counted::mark(&local);
  counted::mark((char *)pm.get_start() + 4);
  ASSERT_EQ(counted::get(0, 64), 0u);
}

// An object has its marks after a compaction, and a new object in its old place none.
TEST(CountedWordsTest, CompactionTakesTheMarksAlong) {
  alaska::Runtime runtime;
  auto *tc = runtime.new_threadcache();
  std::vector<void *> hs;
  for (int i = 0; i < 64; i++) hs.push_back(tc->halloc(48, true));
  auto at = [](void *h) { return (void **)alaska::Mapping::from_handle_safe(h)->get_pointer(); };
  for (int i = 0; i < 64; i++) counted::mark(at(hs[i]) + i % 6);
  void *moved_from = at(hs[63]);
  for (int i = 0; i < 64; i += 2) tc->hfree(hs[i]);
  auto *page = static_cast<alaska::SizedPage *>(runtime.heap.pt.get_unaligned(moved_from));
  ASSERT_GT(page->compact(), 0);
  ASSERT_NE((void *)at(hs[63]), moved_from);
  uintptr_t heap = alaska_counted_heap;
  for (int i = 1; i < 64; i += 2)
    ASSERT_EQ(counted::get(((uintptr_t)at(hs[i]) - heap) / 8, 6), 1u << (i % 6)) << i;
  for (int i = 0; i < 64; i++) {
    void *h = tc->halloc(48, true);
    ASSERT_EQ(counted::get(((uintptr_t)at(h) - heap) / 8, 6), 0u) << i;
  }
  runtime.del_threadcache(tc);
}

#endif
