#include <alaska/internal/alaska_internal_malloc.h>
#include <sys/mman.h>
#include <string.h>
#include <alaska/util/Logger.hpp>
#include <alaska/util/utils.h>
#include <alaska/util/NoStop.hpp>
#include <ck/lock.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>
#include <sys/syscall.h>

static constexpr size_t ALIGNMENT = 16;
static constexpr size_t SLAB_SIZE = 2 * 1024 * 1024;  // 2MB
static constexpr size_t LARGE_THRESHOLD = 64 * 1024;  // 64KB

struct AllocHeader {
  size_t size;  // total size including header, always ALIGNMENT-aligned
};

struct FreeChunk {
  size_t size;
  FreeChunk *next;
};

// Freed chunks of up to BIN_LIMIT bytes go on a list per exact size (chunks are
// never split, so a chunk only ever serves its own size); larger ones on a
// first-fit list. One first-fit list for everything made each allocation walk
// every smaller freed chunk: the cycle collector's tens of thousands of
// map/set nodes turned a collection into minutes.
static constexpr size_t BIN_LIMIT = 4096;
static constexpr size_t NUM_BINS = BIN_LIMIT / ALIGNMENT + 1;

static struct {
  ck::mutex lock;
  char *slab;
  size_t slab_offset;
  size_t slab_remaining;
  FreeChunk *freelist;
  FreeChunk *bins[NUM_BINS];
} state;

// Defined here, in the core's first user: see NoStop.hpp.
__attribute__((tls_model("initial-exec"))) thread_local int alaska::no_stop_depth = 0;
__attribute__((tls_model("initial-exec"))) thread_local volatile sig_atomic_t alaska::no_stop_owed = 0;

// The barrier's signal found this thread in a region, now left: stop the way a
// signalled thread does. The handler stops nothing if that barrier has closed.
void alaska::no_stop_owed_stop(void) {
  int saved = errno;
  no_stop_owed = 0;
  syscall(SYS_tgkill, getpid(), syscall(SYS_gettid), SIGUSR2);
  errno = saved;
}

static inline size_t align_up(size_t n, size_t a) { return (n + a - 1) & ~(a - 1); }

static inline void spin_unlock() { state.lock.unlock(); }

// fork(): held across it, so the child finds the allocator whole.
extern "C" void alaska_internal_fork_lock(void) { state.lock.lock(); }
extern "C" void alaska_internal_fork_unlock(void) { spin_unlock(); }

static void *alloc_large(size_t alloc_size) {
  void *p = mmap(nullptr, alloc_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) return nullptr;
  auto *hdr = static_cast<AllocHeader *>(p);
  hdr->size = alloc_size;
  return reinterpret_cast<char *>(p) + ALIGNMENT;
}

static void *alloc_small(size_t alloc_size) {
  // The barrier callback allocates too: never stop a thread holding the lock.
  alaska::NoStopRegion ns;
  ns.acquire(state.lock);

  if (alloc_size <= BIN_LIMIT) {
    FreeChunk *c = state.bins[alloc_size / ALIGNMENT];
    if (c != nullptr) {
      state.bins[alloc_size / ALIGNMENT] = c->next;
      spin_unlock();
      auto *hdr = reinterpret_cast<AllocHeader *>(c);
      hdr->size = alloc_size;
      return reinterpret_cast<char *>(hdr) + ALIGNMENT;
    }
  } else {
    // Check freelist for a suitable chunk
    FreeChunk **prev = &state.freelist;
    for (FreeChunk *c = state.freelist; c != nullptr; c = c->next) {
      if (c->size >= alloc_size) {
        *prev = c->next;
        spin_unlock();
        auto *hdr = reinterpret_cast<AllocHeader *>(c);
        hdr->size = alloc_size;
        return reinterpret_cast<char *>(hdr) + ALIGNMENT;
      }
      prev = &c->next;
    }
  }

  // Bump-allocate from current slab
  if (state.slab_remaining < alloc_size) {
    void *p = mmap(nullptr, SLAB_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
      spin_unlock();
      return nullptr;
    }
    state.slab = static_cast<char *>(p);
    state.slab_offset = 0;
    state.slab_remaining = SLAB_SIZE;
  }

  char *ptr = state.slab + state.slab_offset;
  state.slab_offset += alloc_size;
  state.slab_remaining -= alloc_size;
  spin_unlock();

  auto *hdr = reinterpret_cast<AllocHeader *>(ptr);
  hdr->size = alloc_size;
  return ptr + ALIGNMENT;
}

extern "C" void *alaska_internal_malloc(size_t size) {
  if (size == 0) size = 1;
  size_t alloc_size = align_up(size + ALIGNMENT, ALIGNMENT);
  if (alloc_size >= LARGE_THRESHOLD) return alloc_large(alloc_size);
  void *p = alloc_small(alloc_size);
  // alaska::printf("malloc(%zu) -> %p\n", size, p);
  return p;
}

extern "C" void alaska_internal_free(void *ptr) {
  if (!ptr) return;
  // alaska::printf("free(%p)\n", ptr);
  auto *hdr = reinterpret_cast<AllocHeader *>(static_cast<char *>(ptr) - ALIGNMENT);
  size_t alloc_size = hdr->size;

  if (alloc_size >= LARGE_THRESHOLD) {
    munmap(hdr, alloc_size);
    return;
  }

  auto *chunk = reinterpret_cast<FreeChunk *>(hdr);
  chunk->size = alloc_size;
  alaska::NoStopRegion ns;
  ns.acquire(state.lock);
  FreeChunk **list = alloc_size <= BIN_LIMIT ? &state.bins[alloc_size / ALIGNMENT] : &state.freelist;
  chunk->next = *list;
  *list = chunk;
  spin_unlock();
}

extern "C" void *alaska_internal_calloc(size_t num, size_t size) {
  size_t total = num * size;
  void *p = alaska_internal_malloc(total);
  if (!p) return nullptr;
  // mmap already zeros pages, but freelist reuse may not be zeroed
  memset(p, 0, total);
  return p;
}
