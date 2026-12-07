#include <gtest/gtest.h>
#include <alaska.h>
#include <stdint.h>
#include <unistd.h>
#include <sched.h>
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>
#include <memory>
#include "libc_thread.hpp"

// Anchorage's compaction against running mutators.

#if ALASKA_ENABLE_ANCHORAGE

// A list node; `extra` more words follow it, so the nodes fill several size
// classes. Every word is a function of (owner, seq): a node read from a stale or
// wrong place does not check out.
struct Node {
  void *next;  // a handle
  uint64_t owner, seq, extra;
  uint64_t check[2];
};

static uint64_t mix(uint64_t a, uint64_t b) {
  uint64_t x = a * 0x9E3779B97F4A7C15ull ^ (b + 0x632BE59BD9B4E019ull);
  x ^= x >> 29;
  return x * 0xBF58476D1CE4E5B9ull;
}

static void fill(Node *n, uint64_t owner, uint64_t seq) {
  n->owner = owner;
  n->seq = seq;
  for (int k = 0; k < 2; k++) n->check[k] = mix(owner, seq + k);
  uint64_t *x = (uint64_t *)(n + 1);
  for (uint64_t k = 0; k < n->extra; k++) x[k] = mix(seq, owner + k);
}

static bool intact(const Node *n, uint64_t owner) {
  if (n->owner != owner || n->extra > 8) return false;
  for (int k = 0; k < 2; k++)
    if (n->check[k] != mix(owner, n->seq + k)) return false;
  const uint64_t *x = (const uint64_t *)(n + 1);
  for (uint64_t k = 0; k < n->extra; k++)
    if (x[k] != mix(n->seq, owner + k)) return false;
  return true;
}

static Node *at(void *h) { return (Node *)alaska_translate(h); }

// Mutators build lists of small objects, check every node, rewrite it, unlink
// and free every other one, and grow the list back, while another thread
// compacts every 5 ms. They are C++ the compiler did not transform: like runtime
// code, they hold alaska_translate's raw pointers in registers and on the stack
// across a barrier, and the barrier's holds keep those objects still.
static void mutate(int t, std::atomic<bool> &stop, std::atomic<long> &bad,
    std::atomic<long> &checked) {
  constexpr int kNodes = 500;
  uint64_t owner = t + 1, seq = 0;
  void *head = nullptr;
  int len = 0;
  while (!stop) {
    while (len < kNodes) {
      uint64_t extra = seq % 5 * 2;
      void *h = alaska_halloc(sizeof(Node) + extra * 8);
      Node *n = at(h);
      n->extra = extra;
      fill(n, owner, seq++);
      n->next = head;
      head = h;
      len++;
    }
    int seen = 0;
    for (void *h = head; h != nullptr; h = at(h)->next, seen++) {
      if (!intact(at(h), owner)) bad++;
      fill(at(h), owner, seq++);
      if (seen % 16 == 0) {
        // Write through a raw pointer held across a pause, as a barrier lands in
        // it: a write to where the object was is lost.
        Node *volatile n = at(h);
        usleep(50);
        uint64_t s2 = seq++;
        fill(n, owner, s2);
        if (at(h)->seq != s2 || !intact(at(h), owner)) bad++;
      }
    }
    if (seen != len) bad++;
    checked += seen;
    // Free every other node.
    for (void *h = head; h != nullptr; h = at(h)->next) {
      void *gone = at(h)->next;
      if (gone == nullptr) break;
      at(h)->next = at(gone)->next;
      // The stores were not counted (no store barrier here): free drops none.
      at(gone)->next = nullptr;
      alaska_hfree(gone);
      len--;
    }
  }
  while (head != nullptr) {
    void *next = at(head)->next;
    at(head)->next = nullptr;
    alaska_hfree(head);
    head = next;
  }
}

// `wrapped` mutators made through libalaska's pthread_create, `untracked` by
// libc's: the barrier must stop and scan both kinds.
static void mutators_under_compaction(int wrapped, int untracked) {
  std::atomic<bool> stop{false};
  std::atomic<long> bad{0}, checked{0};
  std::atomic<unsigned long> bytes{0};

  std::thread compactor([&] {
    while (!stop) {
      bytes += alaska_compact();
      usleep(5000);
    }
  });

  std::vector<std::thread> mutators;
  for (int t = 0; t < wrapped; t++)
    mutators.emplace_back([&, t] { mutate(t, stop, bad, checked); });
  std::vector<std::unique_ptr<LibcThread>> others;
  for (int t = 0; t < untracked; t++) {
    others.emplace_back(new LibcThread([&, t] { mutate(wrapped + t, stop, bad, checked); }));
    EXPECT_TRUE(others.back()->ok());
  }

  // Two seconds of wall time (a sleep stretches by the time stopped in barriers).
  auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (std::chrono::steady_clock::now() < end) usleep(10000);
  stop = true;
  for (auto &m : mutators) m.join();
  for (auto &m : others) m->join();
  compactor.join();
  EXPECT_EQ(bad.load(), 0);
  EXPECT_GT(checked.load(), 0);
  EXPECT_GT(bytes.load(), 0ul);
}

TEST(Compaction, MutatorsKeepTheirDataUnderCompaction) { mutators_under_compaction(6, 0); }

// Half of them made by libc's pthread_create, which the barrier never heard of.
// A smoke test: it does not catch a barrier that skips them within 2 s (their
// objects seldom move); AnUntrackedThreadsRawPointerHoldsItsObject does.
TEST(Compaction, UntrackedMutatorsKeepTheirDataUnderCompaction) {
  mutators_under_compaction(4, 4);
}

// A program's own pin: its object stays where it is, and a barrier leaves the pin
// alone. (main-rc's barrier pinned and unpinned what a stack named through the
// same bit, so a pinned handle on the stack came out of a barrier unpinned.) A
// control object, unpinned, moves. Handles and bases are kept complemented, and
// the stack scrubbed, so that only the pin keeps the pinned one still.
static uintptr_t hide(void *p) { return ~(uintptr_t)p; }
static void *unhide(uintptr_t x) { return (void *)~x; }

__attribute__((noinline)) static void pin_setup(volatile uintptr_t *out) {
  void *hs[512];
  for (int i = 0; i < 512; i++) hs[i] = alaska_halloc(56);
  alaska_pin(hs[510]);
  out[0] = hide(hs[510]);
  out[1] = hide(alaska_translate(hs[510]));
  out[2] = hide(hs[511]);
  out[3] = hide(alaska_translate(hs[511]));
  for (int i = 0; i < 510; i++) alaska_hfree(hs[i]);
#if ALASKA_ENABLE_REFCOUNT
  alaska_refcount_reclaim();  // drains the queued frees
#endif
}

__attribute__((noinline)) static void scrub(void) {
  volatile char buf[64 * 1024];
  for (size_t i = 0; i < sizeof(buf); i += 8) *(volatile uint64_t *)&buf[i] = 0;
}

__attribute__((noinline)) static bool moved(volatile uintptr_t *out, int k) {
  return alaska_translate(unhide(out[k])) != unhide(out[k + 1]);
}

TEST(Compaction, AProgramsPinKeepsItsObjectAndOutlivesTheBarrier) {
  volatile uintptr_t out[4];
  pin_setup(out);
  scrub();
  for (int round = 0; round < 50 && !moved(out, 2); round++) {
    alaska_compact();
    scrub();
  }
  EXPECT_TRUE(moved(out, 2));   // the control
  EXPECT_FALSE(moved(out, 0));  // the pinned one
  EXPECT_EQ(alaska_is_pinned(unhide(out[0])), 1);
  // Named by this stack during a barrier: still pinned after it.
  void *volatile on_stack = unhide(out[0]);
  alaska_compact();
  EXPECT_EQ(alaska_is_pinned(on_stack), 1);
  alaska_unpin(unhide(out[0]));
  alaska_hfree(unhide(out[0]));
  alaska_hfree(unhide(out[2]));
}

// A raw pointer a stopped thread holds keeps its object still, wherever in its
// heap page the object lies: here near the page's end. Once the thread lets go,
// the object moves.
static constexpr uintptr_t kPage = 64 * 1024;  // alaska::page_size

__attribute__((noinline)) static uintptr_t near_page_end(void) {
  // Fill pages; keep one object in the last 4 KiB of a page and free the rest
  // of that page, so it has holes to move down into.
  std::vector<void *> hs;
  void *target = nullptr;
  for (int i = 0; i < 20000 && target == nullptr; i++) {
    hs.push_back(alaska_halloc(48));
    uintptr_t p = (uintptr_t)alaska_translate(hs.back());
    if (i > 2000 && (p & (kPage - 1)) > kPage - 4096) target = hs.back();
  }
  uintptr_t page = (uintptr_t)alaska_translate(target) & ~(kPage - 1);
  for (void *h : hs)
    if (h != target && ((uintptr_t)alaska_translate(h) & ~(kPage - 1)) == page) alaska_hfree(h);
#if ALASKA_ENABLE_REFCOUNT
  alaska_refcount_reclaim();  // drains the queued frees
#endif
  return hide(target);
}

__attribute__((noinline)) static bool moved(uintptr_t handle, uintptr_t base) {
  return alaska_translate(unhide(handle)) != unhide(base);
}

TEST(Compaction, ARawPointerNearAPagesEndHoldsItsObject) {
  // The holder takes the raw pointer only, not the handle, when step is 0.
  std::atomic<int> step{-1};
  volatile uintptr_t target, at;  // complemented: this frame must not hold the page
  std::thread holder([&] {
    void *volatile raw = nullptr;
    while (step != 2) {
      if (step == 0) {
        raw = unhide(at);
        step = 1;
      }
      sched_yield();
    }
    (void)raw;
  });
  // The barrier thread may compact between the translation and the hold (in the
  // gcc build it did, every time, while the holder thread was starting): then
  // start again with a new object, until the hold is on the object's place.
  for (int tries = 0;; tries++) {
    if (tries == 20) {
      step = 2;
      holder.join();
      FAIL() << "the barrier thread moved every object before it was held";
    }
    target = near_page_end();
    at = hide(alaska_translate(unhide(target)));
    step = 0;
    while (step != 1) sched_yield();
    if (!moved(target, at)) break;  // held at its place from here on
    alaska_hfree(unhide(target));
  }
  scrub();
  for (int round = 0; round < 5; round++) alaska_compact();
  EXPECT_FALSE(moved(target, at));
  step = 2;
  holder.join();
  scrub();
  for (int round = 0; round < 50 && !moved(target, at); round++) {
    alaska_compact();
    scrub();
  }
  EXPECT_TRUE(moved(target, at));
  alaska_hfree(unhide(target));
}

// The same for a thread libc's pthread_create made, which never registered with
// the barrier: it reads and writes the object through its raw pointer all the
// while barriers compact, and the object stays where it is, its words intact.
static uint64_t word_of(uint64_t v, int k) { return mix(v, 0x5150 + k); }

// In a frame of its own, so that scrub() wipes the raw pointer it takes.
__attribute__((noinline)) static bool words_are(uintptr_t handle, uint64_t v, int n) {
  uint64_t *p = (uint64_t *)alaska_translate(unhide(handle));
  for (int k = 0; k < n; k++)
    if (p[k] != word_of(v, k)) return false;
  return true;
}

TEST(Compaction, AnUntrackedThreadsRawPointerHoldsItsObject) {
  constexpr int kWords = 6;  // the object's 48 bytes
  // step 0: hold `at`; 1: held; 3: read and write through it; 4: stop, 5: stopped;
  // 2: end.
  std::atomic<int> step{-1};
  std::atomic<long> bad{0}, rounds{0};
  std::atomic<uint64_t> last{0};
  volatile uintptr_t target, at;  // complemented: this frame must not hold the page
  LibcThread holder([&] {
    uint64_t *volatile raw = nullptr;
    uint64_t v = 0;
    while (step != 2) {
      int s = step;
      if (s == 0) {
        raw = (uint64_t *)unhide(at);
        step = 1;
      } else if (s == 3) {
        uint64_t *p = raw;
        if (v != 0)
          for (int k = 0; k < kWords; k++)
            if (p[k] != word_of(v, k)) bad++;
        v++;
        for (int k = 0; k < kWords; k++) p[k] = word_of(v, k);
        last = v;
        rounds++;
      } else if (s == 4) {
        step = 5;
      } else {
        sched_yield();
      }
    }
    (void)raw;
  });
  ASSERT_TRUE(holder.ok());
  for (int tries = 0;; tries++) {
    if (tries == 20) {
      step = 2;
      holder.join();
      FAIL() << "the barrier thread moved every object before it was held";
    }
    target = near_page_end();
    at = hide(alaska_translate(unhide(target)));
    step = 0;
    while (step != 1) sched_yield();
    if (!moved(target, at)) break;  // held at its place from here on
    alaska_hfree(unhide(target));
  }
  step = 3;
  scrub();
  for (int round = 0; round < 5; round++) {
    alaska_compact();
    usleep(2000);
  }
  step = 4;
  while (step != 5) sched_yield();
  EXPECT_FALSE(moved(target, at));
  EXPECT_EQ(bad.load(), 0);
  EXPECT_GT(rounds.load(), 0);
  EXPECT_TRUE(words_are(target, last, kWords));
  step = 2;
  holder.join();
  scrub();
  // Let go: now it moves.
  for (int round = 0; round < 50 && !moved(target, at); round++) {
    alaska_compact();
    scrub();
  }
  EXPECT_TRUE(moved(target, at));
  alaska_hfree(unhide(target));
}

// The barrier's page holds have one bit per heap page: every address of a page
// maps to the page's bit, and the next page to the next bit, wherever mmap put
// the heap's start. (Bits counted from that start, 4 KiB aligned, split each
// 64 KiB page in two.)
namespace alaska::barrier {
  size_t page_hold_index(void *addr);
}

TEST(Compaction, EveryAddressOfAHeapPageHasThePagesHoldBit) {
  alaska_compact();  // the holds exist after a first barrier
  void *h = alaska_halloc(48);
  char *page = (char *)((uintptr_t)alaska_translate(h) & ~(kPage - 1));
  size_t bit = alaska::barrier::page_hold_index(page);
  ASSERT_NE(bit, SIZE_MAX);
  for (uintptr_t off = 0; off < kPage; off += 4096) {
    EXPECT_EQ(alaska::barrier::page_hold_index(page + off), bit) << off;
    EXPECT_EQ(alaska::barrier::page_hold_index(page + off + 4095), bit) << off;
  }
  EXPECT_EQ(alaska::barrier::page_hold_index(page + kPage), bit + 1);
  EXPECT_EQ(alaska::barrier::page_hold_index(page - 1), bit - 1);
  alaska_hfree(h);
}

#else

// A build without Anchorage moves nothing, whatever it is asked.
TEST(Compaction, NothingMovesWithoutAnchorage) {
  void *h = alaska_halloc(40);
  alaska_hfree(alaska_halloc(40));
  void *p = alaska_translate(h);
  EXPECT_EQ(alaska_compact(), 0ul);
  EXPECT_EQ(alaska_translate(h), p);
  alaska_hfree(h);
}

#endif
