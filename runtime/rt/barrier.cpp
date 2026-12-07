/*
 * This file is part of the Alaska Handle-Based Memory Management System
 *
 * Copyright (c) 2023, Nick Wanninger <ncw@u.northwestern.edu>
 * Copyright (c) 2023, The Constellation Project
 * All rights reserved.
 *
 * This is free software.  You are permitted to use, redistribute,
 * and modify it as specified in the file "LICENSE".
 */
#include "./StackMapParser.h"
#include <alaska/config.h>


#include <dlfcn.h>

#include <alaska.h>
#include <alaska/util/utils.h>
#include <alaska/alaska.hpp>
#include <rt/barrier.hpp>
#include <alaska/core/Runtime.hpp>
#include <alaska/core/ThreadRegistry.hpp>
#include <alaska/handles/gc_bitmaps.hpp>
#include <alaska/util/NoStop.hpp>

#include <ck/lock.h>
#include <ck/map.h>
#include <ck/set.h>
#include <ck/vec.h>
#include <ck/func.h>

#include <ucontext.h>
#include <execinfo.h>
#include <pthread.h>
#include <alaska/util/list_head.h>
#include <stdbool.h>
#include <sys/signal.h>
#include <sys/mman.h>
#include <link.h>
#include <string.h>
#include <assert.h>
#include <limits.h>
#include <sched.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <linux/futex.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/uio.h>


enum class StackState {
  ManagedTracked,    // The thread is in managed code, at a poll. (safe to join barrier)
  ManagedUntracked,  // The thread is in managed code, but not at a poll
  Unmanaged,         // The thread is in unmanaged code. (save to join barrier)
};


struct PinSetInfo {
  char type = '?';
  uint32_t count = 0;   // How many entries?
  uint32_t regNum = 0;  // Which libunwind register?
  int32_t offset = 0;   // offset from that register?
};

struct StackMapping {
  bool direct;
  uint32_t regNum;
  int32_t offset;
  uint64_t id;
};

struct ManagedBlobRegion {
  uintptr_t start, end;
};


static ck::vec<ManagedBlobRegion> managed_blob_text_regions;
static ck::map<uintptr_t, PinSetInfo> pin_map;
// the return addresses from calls to potentially blocking functions
static ck::set<uintptr_t> block_rets;


#ifdef __amd64__
using inst_t = uint16_t;
#endif
#ifdef __aarch64__
using inst_t = uint32_t;
#endif
#ifdef __riscv
using inst_t = uint16_t;
#endif

struct PatchPoint {
  inst_t* pc;
  inst_t inst_nop;
  inst_t inst_sig;
};
static ck::vec<PatchPoint> patchPoints;



static void patchSignal() {
  for (auto& p : patchPoints) {
    __atomic_store_n(p.pc, p.inst_sig, __ATOMIC_RELEASE);
  }
}


static void patchNop(void) {
  for (auto& p : patchPoints) {
    __atomic_store_n(p.pc, p.inst_nop, __ATOMIC_RELEASE);
  }
}

static void join_init(void);
static void setup_signal_handlers(void);
static void clear_pending_signals(void);



enum class JoinReason { Signal, Safepoint };


#define ALASKA_THREAD_TRACK_STATE_T AlaskaThreadState
#define ALASKA_THREAD_TRACK_INIT join_init();
#include <alaska/util/thread_tracking.in.hpp>




static pthread_mutex_t barrier_lock = PTHREAD_MUTEX_INITIALIZER;

// --- The rendezvous -----------------------------------------------------------
// dev-rc: was a pthread_barrier sized to the thread count, which waited forever for
// a participant that never arrived (a thread that exited without leaving, one
// spinning in a no-stop region) while holding every lock the barrier takes.
//
// Each barrier has an odd epoch, and rv_epoch is even between barriers. A
// participant arriving in the signal handler takes the epoch; an even one means no
// barrier is open (a stale signal) and it returns. Otherwise it does its join work,
// publishes `joined_epoch`, and sleeps on the futex until the epoch moves on, then
// publishes `left_epoch`. The orchestrator counts a thread as gathered only by
// `joined_epoch == epoch`, so a late arrival from an earlier barrier never counts,
// and it gives up -- the barrier fails, nothing runs -- when one does not arrive.
static int rv_epoch = 0;
static int barrier_open_epoch = 0;  // the orchestrator's open barrier, 0 if none
static bool untracked_all_left(int e);

static void rv_wake_all(void) {
  syscall(SYS_futex, &rv_epoch, FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0);
}

// Participant: sleep until barrier `e` is over (async-signal-safe).
static void rv_park(int e) {
  while (__atomic_load_n(&rv_epoch, __ATOMIC_ACQUIRE) == e)
    syscall(SYS_futex, &rv_epoch, FUTEX_WAIT_PRIVATE, e, nullptr, nullptr, 0);
}

// Orchestrator: end barrier `e`, and wait for every thread that joined it to have
// left, so none still runs its leave work when the world resumes.
static void rv_release(int e) {
  __atomic_store_n(&rv_epoch, e + 1, __ATOMIC_RELEASE);
  rv_wake_all();
  while (true) {
    bool all_left = true;
    alaska::thread_tracking::threads().for_each_locked([&](auto thread, AlaskaThreadState* state) {
      if (state == &alaska::thread_tracking::my_state) return;
      if (__atomic_load_n(&state->joined_epoch, __ATOMIC_ACQUIRE) == e &&
          __atomic_load_n(&state->left_epoch, __ATOMIC_ACQUIRE) != e)
        all_left = false;
    });
    if (all_left && untracked_all_left(e)) break;
    sched_yield();
  }
}




void alaska_remove_from_local_lock_list(void* ptr) { return; }
static void alaska_dump_thread_states_r(void) {
  struct info* pos;
  alaska::thread_tracking::threads().for_each_locked([&](auto thread, AlaskaThreadState* state) {
    if (state->escaped == 0) {
      printf("\e[0m. ");  // a thread will join a barrier (not out to lunch)
    } else {
      printf("\e[41m. ");  // a thread will need to be interrupted (out to lunch)
    }
  });
  printf("\e[0m\n");
}

void alaska_dump_thread_states(void) {
  auto lk = alaska::thread_tracking::threads().take_lock();
  alaska_dump_thread_states_r();
}


static StackState get_stack_state(uintptr_t return_address) {
  if (pin_map.contains(return_address)) {
    return StackState::ManagedTracked;
  }

  for (auto [start, end] : managed_blob_text_regions) {
    if (return_address >= start && return_address < end) {
      return StackState::ManagedUntracked;
    }
  }

  return StackState::Unmanaged;
}



// --- Barrier holds -------------------------------------------------------------
// A hold keeps compaction from moving an object a stopped thread may hold a raw
// pointer into; the GC needs none. As main-rc (a57948bb, cc8f8e04), a conservative
// scan of each stopped thread's stack and registers, and only in a build that
// compacts. Two kinds:
//  - a word that names a live handle, or its mapping, holds that object: compiled
//    code keeps every handle it holds a raw pointer from in its pin set on the
//    stack, and runtime code keeps the handle or the mapping (alaska.hpp's
//    ALASKA_KEEP_HANDLE_ALIVE where it would not);
//  - a word that points into the heap holds the whole page it points into, and
//    the one before it (a pointer one past an object's end): runtime code (the
//    allocator, hrealloc's copy, a byte copy by uninstrumented code) holds raw
//    pointers, and a thread stopped halfway through a page's free lists holds a
//    block of that page. The page bits are set from the signal handler, without
//    reading the page.
// dev-rc: main-rc set and cleared the handle's pinned bit, so a barrier took a
// program's own alaska_pin away; the holds are side bitmaps, cleared at each
// barrier, and alaska_pin is left alone.
#if ALASKA_ENABLE_ANCHORAGE
static constexpr bool kBarrierHolds = true;
#else
static constexpr bool kBarrierHolds = false;
#endif

static uint64_t* g_page_holds = nullptr;  // one bit per heap page
static uintptr_t g_heap_lo, g_heap_size;
static size_t g_page_hold_words = 0;
static size_t g_page_hold_hi = 0;          // the bits are all below word hi (never lowered)
static int g_holds_incomplete = 0;         // a stopped thread could not be scanned

// The live mapping a word names, as a handle or as a pointer to the mapping
// (runtime code -- hfree, the store barriers -- keeps the mapping and may drop
// the handle), or null. Async-signal-safe: is_live_handle reads no lock.
static inline alaska::Mapping* word_mapping(void* word) {
  alaska::Mapping* m;
  auto& ht = alaska::Runtime::get().handle_table;
  if (alaska::Mapping::could_be_aligned_handle(word)) {  // cheap early-out
    m = alaska::Mapping::from_handle(word);
  } else {
    uintptr_t base = (uintptr_t)ht.get_base();
    if ((uintptr_t)word - base >= ht.capacity() * alaska::HandleTable::map_granularity)
      return nullptr;
    m = (alaska::Mapping*)word;
  }
  return ht.is_live_handle(m) ? m : nullptr;
}

// The live handle whose object a raw heap address points into, or null. For a
// conservative scan, which runs in the signal handler while other threads may
// still allocate and free: only the heap's own pages are read (heap pages are
// never unmapped, and a page's header and object are never deleted), each header
// is bounded by its page, and the mapping must be live and name this object
// back. A word that races a free or an allocation yields some live handle or
// none: at worst one object kept a barrier longer. Async-signal-safe.
static inline alaska::Mapping* raw_mapping(uintptr_t a) {
  auto& rt = alaska::Runtime::get();
  auto* ph = (alaska::HeapPageHeader*)(a & ~(uintptr_t)(alaska::page_size - 1));
  if (!rt.heap.contains((void*)a) || !rt.heap.contains(ph)) return nullptr;
  if (__atomic_load_n(&ph->magic, __ATOMIC_ACQUIRE) != alaska::HeapPageHeader::expected_magic)
    return nullptr;
  alaska::HeapPage* page = __atomic_load_n(&ph->owner, __ATOMIC_RELAXED);
  if (page == nullptr) return nullptr;
  alaska::ObjectHeader* h = page->scan_header_containing((void*)a);
  if (h == nullptr) return nullptr;
  uint64_t header_data;  // one load: the header is packed (its handle id, low half)
  __builtin_memcpy(&header_data, (const void*)h, sizeof(header_data));
  uint32_t id = (uint32_t)header_data;
  if (id == 0) return nullptr;
  alaska::Mapping* m = alaska::Mapping::from_handle_id(id);
  if (!rt.handle_table.is_live_handle(m) || m->get_pointer() != h->data()) return nullptr;
  return m;
}

// The bit of the heap page holding `a`, or SIZE_MAX outside the heap.
static inline size_t page_hold_index(uintptr_t a) {
  if (a - g_heap_lo >= g_heap_size) return SIZE_MAX;
  return (a - g_heap_lo) >> alaska::page_shift_factor;
}

static inline void hold_page(uintptr_t a) {
  size_t i = page_hold_index(a);
  if (i == SIZE_MAX) return;
  __atomic_fetch_or(&g_page_holds[i >> 6], 1ULL << (i & 63), __ATOMIC_RELEASE);
  size_t hi = (i >> 6) + 1, cur = __atomic_load_n(&g_page_hold_hi, __ATOMIC_RELAXED);
  while (cur < hi && !__atomic_compare_exchange_n(
                         &g_page_hold_hi, &cur, hi, true, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
  }
}

// Before any participant is signalled: this barrier's holds start empty.
static void holds_begin(void) {
  if (!kBarrierHolds) return;
  if (g_page_holds == nullptr) {
    // From the page boundary at or below the heap's start: the heap's pages sit
    // on page_size boundaries, but mmap gave its start only a 4 KiB one, and a
    // bit per page must not straddle two pages.
    auto& heap = alaska::Runtime::get().heap;
    uintptr_t start = (uintptr_t)heap.base_pointer();
    g_heap_lo = start & ~(uintptr_t)(alaska::page_size - 1);
    g_heap_size = start + heap.size() - g_heap_lo;
    g_page_hold_words = ((g_heap_size >> alaska::page_shift_factor) + 1 + 63) / 64;
    void* mem = mmap(nullptr, g_page_hold_words * sizeof(uint64_t), PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    ALASKA_ASSERT(mem != MAP_FAILED, "failed to map the barrier's page holds");
    g_page_holds = (uint64_t*)mem;
  }
  // hi only grows: a late participant of a failed barrier, still in hold_page,
  // may set a bit after this clear, and the next barrier's clear reaches it.
  memset(g_page_holds, 0, __atomic_load_n(&g_page_hold_hi, __ATOMIC_ACQUIRE) * sizeof(uint64_t));
  alaska::gc::held_clear();
  __atomic_store_n(&g_holds_incomplete, 0, __ATOMIC_RELAXED);
}

static constexpr long kRedZone = 128;  // see the handler

// Why a stack cannot be scanned. Each is said once, by its address.
static const char kNoAttr[] = "pthread_getattr_np failed";
static const char kNoOwnStack[] = "it never registered, and its stack cannot be read";
static const char kNoMapping[] = "its stack pointer is in no mapping of /proc/self/maps";
static const char kTooBig[] = "its stack is over 256 MiB";
static const char kUnreadable[] = "part of its stack could not be read";
static const char kOffStack[] =
    "its stack pointer is outside the stack it registered with: a stack of its own making, "
    "as a coroutine's";

// The first time `why` is said through `said` (async-signal-safe: no lock).
static bool first_time(const char** said, int n, const char* why) {
  for (int i = 0; i < n; i++) {
    const char* cur = nullptr;
    if (__atomic_compare_exchange_n(&said[i], &cur, why, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
      return true;
    if (cur == why) return false;
  }
  return false;
}

// A thread with roots and no stack top on record: nothing may move. Says so
// once per cause, naming the thread and why (write(2): this may run in the
// signal handler).
static void holds_cannot(long tid, const char* why) {
  __atomic_store_n(&g_holds_incomplete, 1, __ATOMIC_RELEASE);
  static const char* said[8];
  if (!first_time(said, 8, why)) return;
  char msg[400];
  int n = why == kOffStack
              ? snprintf(msg, sizeof(msg),
                    "alaska: thread %ld runs on a stack alaska did not record (%s), so a "
                    "barrier that stops it there cannot scan it: that barrier compacts "
                    "nothing. Fix: run code that holds handles on the thread's own stack\n",
                    tid, why)
              : snprintf(msg, sizeof(msg),
                    "alaska: thread %ld has no known stack top (%s), so its stack "
                    "cannot be scanned: the heap is not compacted while it runs\n",
                    tid, why);
  if (n > 0) (void)!write(STDERR_FILENO, msg, n);
}

bool alaska::barrier::holds_complete(void) {
  return !__atomic_load_n(&g_holds_incomplete, __ATOMIC_ACQUIRE);
}
bool alaska::barrier::held(alaska::Mapping* m) { return alaska::gc::held_test(m); }
size_t alaska::barrier::page_hold_index(void* addr) { return ::page_hold_index((uintptr_t)addr); }
bool alaska::barrier::page_held(alaska::HeapPage* page) {
  size_t i = ::page_hold_index((uintptr_t)page->start());
  return (__atomic_load_n(&g_page_holds[i >> 6], __ATOMIC_ACQUIRE) >> (i & 63)) & 1;
}



// --- Stackscan "present" scan during the barrier ------------------------------
// The stackscan collector reclaims zero-refcount handles that are not on any
// thread's stack. It reuses THIS barrier: while the world is stopped, each
// participating thread conservatively scans its own [sp, stack_top) + saved
// registers and marks every handle-looking word into the present bitmap (a safe
// superset of its true stack roots: it never frees a live handle). The same walk
// takes the compaction holds above. The orchestrator marks its own stack and the
// program's globals, then runs the reclaim (and the cycle collector, which takes
// a present handle as a root) in the barrier callback. The scan runs inside the
// existing barrier signal handler -- no extra signal, no extra rendezvous.
//
// dev-rc: armed per orchestrator (present_scan_arm arms the calling
// thread), and begin() clears the bitmap under barrier_lock, so two threads that
// both want a barrier cannot clear each other's marks.
// dev-rc: the reclaim and the collector take what no scanned stack, register or
// global holds as unreferenced. Only x86-64 scans a stopped thread's stack and
// registers; elsewhere they would free what a thread still holds.
#if ALASKA_ENABLE_CYCLE_COLLECTION && !defined(__amd64__)
#error "ALASKA_ENABLE_CYCLE_COLLECTION needs the barrier's stack and register scan, x86-64 only"
#endif
#if ALASKA_ENABLE_ANCHORAGE && !defined(__amd64__)
#error "ALASKA_ENABLE_ANCHORAGE needs the barrier's stack and register scan, x86-64 only"
#endif

#if ALASKA_ENABLE_REFCOUNT
static volatile int g_present_scan = 0;
// Set when a thread that holds roots could not be scanned (its stack top is
// unknown): this barrier's marks miss its stack, so the GC must not use them.
static int g_present_incomplete = 0;

// A thread with roots and no stack top on record: the marks are incomplete. Says
// so once per cause, naming the thread and why (write(2): this may run in the
// signal handler).
static void present_scan_cannot(long tid, const char* why) {
  __atomic_store_n(&g_present_incomplete, 1, __ATOMIC_RELEASE);
  static const char* said[8];
  if (!first_time(said, 8, why)) return;
  char msg[400];
  int n = why == kOffStack
              ? snprintf(msg, sizeof(msg),
                    "alaska: thread %ld runs on a stack alaska did not record (%s), so a "
                    "barrier that stops it there cannot scan it: that barrier frees nothing "
                    "(no GC). Fix: run code that holds handles on the thread's own stack\n",
                    tid, why)
              : snprintf(msg, sizeof(msg),
                    "alaska: thread %ld has no known stack top (%s), so its stack "
                    "cannot be scanned: the GC frees nothing while it runs\n",
                    tid, why);
  if (n > 0) (void)!write(STDERR_FILENO, msg, n);
}
static thread_local bool present_scan_armed = false;
static inline bool present_scanning(void) { return g_present_scan; }
#else
static inline void present_scan_cannot(long, const char*) {}
static inline bool present_scanning(void) { return false; }
#endif

// One word of a stopped thread's stack or registers, or of the globals: a live
// handle (or its mapping) it names is marked present, and held; a heap address
// holds its page (see hold_page). A thread's (not the globals') heap address
// also marks present the object it points into or one past the end of: a thread
// may use an object through a raw pointer alone (compiled code past the handle's
// last use, runtime code that kept the translation, alaska_inc_handles_in_range
// scanning a copy), and the GC must not free it under that thread, whatever its
// count. A page-header read and a few loads per heap address. Async-signal-safe.
static inline void scan_word(void* word, bool present, bool hold, bool thread = true) {
  alaska::Mapping* m = word_mapping(word);
  if (m != nullptr) {
    if (present) alaska::gc::present_mark(m);
    if (hold) alaska::gc::held_mark(m);
    return;
  }
  if (present && thread) {
    if (alaska::Mapping* r = raw_mapping((uintptr_t)word)) alaska::gc::present_mark(r);
    if (alaska::Mapping* r = raw_mapping((uintptr_t)word - 1)) alaska::gc::present_mark(r);
  }
  if (hold) {
    hold_page((uintptr_t)word);
    hold_page((uintptr_t)word - 1);
  }
}

static void scan_range(void* lo, void* hi, bool present, bool hold, bool thread = true) {
  if (!lo || !hi || lo >= hi) return;
  for (void** p = (void**)lo; p < (void**)hi; ++p)
    scan_word(*p, present, hold, thread);
}

static void scan_registers(ucontext_t* uc, bool present, bool hold) {
#if defined(__amd64__)
  for (int i = 0; i < NGREG; i++)
    scan_word((void*)uc->uc_mcontext.gregs[i], present, hold);
#endif
}

// Called from the barrier signal handler on each participating thread: mark
// present (if this barrier scans) and hold (if this build compacts) what its
// stack and registers name. `sp_lo` is the thread's stack pointer at the
// interrupt.
static void scan_self(void* sp_lo, ucontext_t* uc) {
  bool present = present_scanning(), hold = kBarrierHolds;
  if (!present && !hold) return;
  if (alaska::thread_tracking::my_state.holds_no_roots) return;
  void* sp_hi = alaska::thread_tracking::my_state.stack_top;
  void* stack_lo = alaska::thread_tracking::my_state.stack_lo;
  void* sp = (char*)sp_lo + kRedZone;
  const char* why = !sp_hi ? kNoAttr : sp < stack_lo || sp >= sp_hi ? kOffStack : nullptr;
  if (why) {
    // dev-rc: on a stack of its own making the scan from sp to the recorded top
    // ran through unmapped memory (sp below) or scanned nothing (sp above), and
    // neither stack's extent is known here.
    long tid = syscall(SYS_gettid);
    if (present) present_scan_cannot(tid, why);
    if (hold) holds_cannot(tid, why);
    return;
  }
  if (sp_lo < stack_lo) sp_lo = stack_lo;  // the red zone, at the stack's very end
  scan_range(sp_lo, sp_hi, present, hold);
  scan_registers(uc, present, hold);
}

static bool scan_own_untracked(void* sp_lo, bool present, bool hold);

// The orchestrator's own stack, as the participants do theirs in the handler.
// Callee-saved registers may hold a caller's handles: have them all spilled into
// this frame, then scan from the bottom of it.
__attribute__((noinline)) static void scan_own(bool present, bool hold) {
  if (!present && !hold) return;
  if (alaska::thread_tracking::my_state.holds_no_roots) return;
  void* sp_hi = alaska::thread_tracking::my_state.stack_top;
  __builtin_unwind_init();
  void* sp_lo = __builtin_alloca(2 * sizeof(void*));
  if (sp_hi && (sp_lo < alaska::thread_tracking::my_state.stack_lo || sp_lo >= sp_hi)) {
    long tid = syscall(SYS_gettid);  // on a stack of its own making (scan_self)
    if (present) present_scan_cannot(tid, kOffStack);
    if (hold) holds_cannot(tid, kOffStack);
    return;
  }
  if (sp_hi) return scan_range(sp_lo, sp_hi, present, hold);
  // dev-rc: an orchestrator that never registered (alaska_compact from a thread
  // libc made): its stack as an untracked thread's (below).
  bool untracked = alaska::thread_tracking::my_state.tid == 0;
  if (untracked && scan_own_untracked(sp_lo, present, hold)) return;
  long tid = syscall(SYS_gettid);
  const char* why = untracked ? kNoOwnStack : kNoAttr;
  if (present) present_scan_cannot(tid, why);
  if (hold) holds_cannot(tid, why);
}

#if ALASKA_ENABLE_REFCOUNT
void alaska::barrier::present_scan_arm(bool on) { present_scan_armed = on; }
bool alaska::barrier::present_scan_complete(void) {
  return present_scan_armed && !__atomic_load_n(&g_present_incomplete, __ATOMIC_ACQUIRE);
}

// The main executable's initialized data + BSS hold handle-typed C globals, which are GC roots
// exactly like the stack and registers -- but nothing else scans them. A handle reachable ONLY
// through a global (or a refcount-0 handle parked there, e.g. a long-lived root in a static) is
// otherwise invisible to the present-set and reclaim_dead_handles frees it. Conservatively mark
// every handle-looking word in the main image's writable segments present, ONCE per barrier
// (globals are shared, so the orchestrator does this rather than every participant -- unlike the
// per-thread stack/register scan above). This does NOT cover shared-library data segments
// (libalaska/libc globals are runtime-internal, not app roots). Conservative, so any false
// positive only over-retains. The bounds come from the program headers, not from
// __data_start/_end: ld defines its own _end in this library too, and -Bsymbolic-functions
// binds that untyped symbol here, so the scan ran from the executable's data to our own _end.
// dev-rc: found once, at load, through dl_iterate_phdr, whose first object is the executable
// and which gives its load base, PIE or not, with a PT_PHDR or without; a barrier takes no
// loader lock (a thread stopped in dlopen holds it).
struct GlobalsRange {
  uintptr_t lo, hi;
};
static GlobalsRange g_globals[16];
static int g_nglobals = -1;  // -1: the program headers were not found

static int find_globals(struct dl_phdr_info* info, size_t, void*) {
  g_nglobals = 0;
  for (int i = 0; i < info->dlpi_phnum && g_nglobals < 16; i++) {
    auto& ph = info->dlpi_phdr[i];
    if (ph.p_type != PT_LOAD || !(ph.p_flags & PF_W)) continue;
    uintptr_t lo = info->dlpi_addr + ph.p_vaddr;
    g_globals[g_nglobals++] = {(lo + 7) & ~(uintptr_t)7, lo + ph.p_memsz};
  }
  return 1;  // the executable only
}

__attribute__((constructor(101))) static void globals_init(void) {
  dl_iterate_phdr(find_globals, nullptr);
}

// The globals cannot be found: the marks miss them, so the GC must not use them.
// Says so once.
static void globals_scan_cannot(void) {
  __atomic_store_n(&g_present_incomplete, 1, __ATOMIC_RELEASE);
  static int said = 0;
  if (__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) return;
  static const char msg[] =
      "alaska: the program's headers were not found, so its globals cannot be scanned: the "
      "GC frees nothing\n";
  (void)!write(STDERR_FILENO, msg, sizeof(msg) - 1);
}

static void scan_globals_present(void) {
  if (!g_present_scan) return;
  if (g_nglobals < 0) return globals_scan_cannot();
  for (int i = 0; i < g_nglobals; i++)
    scan_range((void*)g_globals[i].lo, (void*)g_globals[i].hi, true, false, false);
}

// Open a barrier's present scan, if the orchestrator armed one: a clean bitmap
// before any participant is signalled. The globals wait for present_scan_stopped:
// until every thread has stopped, one can still move a handle from its stack into
// a global after the global was scanned.
static void present_scan_begin(void) {
  if (!present_scan_armed) return;
  __atomic_store_n(&g_present_incomplete, 0, __ATOMIC_RELAXED);
  alaska::gc::present_clear();
  __atomic_store_n(&g_present_scan, 1, __ATOMIC_RELEASE);
}

// The world is stopped: the globals hold still.
static void present_scan_stopped(void) {
  if (!present_scan_armed) return;
  scan_globals_present();
}

static void present_scan_end(void) { __atomic_store_n(&g_present_scan, 0, __ATOMIC_RELEASE); }
#else
// No reclaim pass without reference counting.
static inline void present_scan_begin(void) {}
static inline void present_scan_stopped(void) {}
static inline void present_scan_end(void) {}
void alaska::barrier::present_scan_arm(bool) {}
bool alaska::barrier::present_scan_complete(void) { return false; }
#endif  // ALASKA_ENABLE_REFCOUNT


// --- Threads that never registered ---------------------------------------------
// dev-rc: a thread joins the registry above only through the pthread_create
// wrapper (or alaska_init). One made before libalaska was loaded (it can come by
// dlopen), one whose pthread_create bound to libc's (Python's, under pycallocs),
// one made by clone: no barrier stopped or scanned it, so compaction moved what it
// was using and the GC freed what only it held. Each barrier now takes part with
// every thread of the process:
//  - the orchestrator lists /proc/self/task and gives each thread that is neither
//    registered nor itself a slot here (only it writes the table, under
//    barrier_lock), and signals it with tgkill;
//  - the handler, on such a thread, finds its slot by its tid (loads only: no lock,
//    no allocation, no TLS but initial-exec) and publishes its stopped stack
//    pointer, registers and thread pointer there before it joins;
//  - once every listed thread has stopped, the orchestrator lists again: a thread
//    one of them made before it stopped is listed now, and is stopped in turn;
//  - with the world stopped, the orchestrator scans each one's stack, from 128
//    bytes below its stack pointer to its top (stack_top_of), through
//    process_vm_readv, which stops short instead of faulting if the memory has
//    changed since.
// A slot is let go once its thread has left the process (tgkill finds no such
// task); a tid that comes back under a new thread pointer is a new stack.
// What it costs the program: every thread of the process, not only alaska's, now
// takes SIGUSR2 at every barrier -- a library that uses SIGUSR2 itself has its
// handler replaced (as before), and an interrupted call that is not restarted (a
// sleep, a select with a timeout) returns early more often. The handler reads the
// thread's TLS (initial-exec): a thread clone made without CLONE_SETTLS uses its
// maker's, which is mapped; one made with a TLS that is not set up faults there.
static constexpr int kMaxUntracked = 4096;
static constexpr int kMaxTasks = 16384;
#if defined(__amd64__)
static constexpr int kRegs = NGREG;
#else
static constexpr int kRegs = 1;
#endif
// A stack larger than this is no thread's stack: a thread run on a block of a large
// heap mapping (an arena, the heap's own reservation) would have it all scanned.
// It is not scanned, and the GC and compaction stop, saying why.
static constexpr uintptr_t kMaxStackScan = 256UL << 20;

struct Untracked {
  long tid;           // 0: free
  int epoch;          // the barrier that listed it last
  bool gone;          // has left the process (ESRCH) during this barrier: its tid is free
  // A zombie this barrier: not waited for. Only the main thread stays one (after
  // pthread_exit, till the process ends) and keeps the mark; another thread is a
  // zombie only while a tracer has not reaped it, and is looked at again.
  bool zombie;
  AlaskaThreadState st;  // tid, said_no_stop; the handler's joined_epoch, left_epoch, join_status
  // The handler's, before it joins: where the thread stopped.
  uintptr_t sp, self;
  uintptr_t regs[kRegs];
  // The orchestrator's: the mapping that held sp, and the end of the one that held
  // the thread pointer (0: none), for thread pointer `at`.
  uintptr_t lo, hi, tp_hi, at;
};
static Untracked g_untracked[kMaxUntracked];
static int g_untracked_hi = 0;  // slots [0, hi) have been used
static long g_tasks[kMaxTasks], g_tasks2[kMaxTasks];
static long g_registered[kMaxTasks];
static int g_nregistered = 0;
// The furthest a registered thread's stack has ended above its thread pointer
// (join_init).
static uintptr_t g_tcb_delta = 0;

// The top of a stack, from its stack pointer, its thread pointer, `hi`, the end of
// the readable mapping that holds the stack pointer, and `tp_hi`, that of the one
// that holds the thread pointer (0 if none; both from /proc/self/maps, kept while
// the thread pointer is the same and the stack pointer stays inside). Where the
// thread pointer is the thread's own (`own`: no other thread has it) and lies a
// stack's length above the stack pointer, it is glibc's struct pthread at the top
// of the stack block, which ends at the page boundary past it -- or as far past it
// as a glibc-made registered thread's did, if further -- and not past the end of
// its mapping (above a stack block lies the next one's guard page). Not the stack
// pointer's mapping's end: the kernel merges a stack's mapping with one above it
// of the same kind (the oldest thread's ran into the runtime's tables, whose every
// handle then looked held), and splits it where part of it is mprotect'ed or
// mlock'ed. Else (the main thread, whose thread pointer is not on its stack; a
// thread clone made without CLONE_SETTLS, whose thread pointer is its maker's)
// the stack pointer's mapping's end.
static uintptr_t stack_top_of(uintptr_t sp, uintptr_t tp, uintptr_t hi, uintptr_t tp_hi,
                              bool own) {
  if (!own || tp_hi == 0 || tp <= sp || tp - sp > kMaxStackScan) return hi;
  uintptr_t delta = __atomic_load_n(&g_tcb_delta, __ATOMIC_RELAXED);
  uintptr_t top = (tp + (delta ? delta : 1) + 4095) & ~(uintptr_t)4095;
  return top < tp_hi ? top : tp_hi;
}

// Does another thread than `self` (a registered one, a slot of barrier `e`, the
// orchestrator) have thread pointer `tp`? Then it is not that of `self`'s own.
static bool tp_shared(uintptr_t tp, const AlaskaThreadState* self, int e);

// Is [lo, hi) readable memory, by /proc/self/maps? (For a scan without
// process_vm_readv, which would fault where it is not.)
static bool readable(uintptr_t lo, uintptr_t hi);

size_t alaska::barrier::untracked_slots(void) {
  return __atomic_load_n(&g_untracked_hi, __ATOMIC_ACQUIRE);
}

// The handler's: the slot barrier `e` gave thread `tid`, or null.
static Untracked* untracked_find(long tid, int e) {
  int hi = __atomic_load_n(&g_untracked_hi, __ATOMIC_ACQUIRE);
  for (int i = 0; i < hi; i++) {
    Untracked* u = &g_untracked[i];
    if (__atomic_load_n(&u->tid, __ATOMIC_ACQUIRE) == tid &&
        __atomic_load_n(&u->epoch, __ATOMIC_ACQUIRE) == e)
      return u;
  }
  return nullptr;
}

// Tids, ascending (<algorithm> clashes with ck/new.h). A listing comes almost in
// order: a shell sort.
static void sort_tids(long* a, int n) {
  for (int gap = n / 2; gap > 0; gap /= 2)
    for (int i = gap; i < n; i++)
      for (int j = i; j >= gap && a[j - gap] > a[j]; j -= gap) {
        long t = a[j];
        a[j] = a[j - gap];
        a[j - gap] = t;
      }
}

// The process's threads into `out`, by system calls (opendir allocates). -1 if
// /proc/self/task cannot be read, -2 if they do not fit.
static int list_tasks_once(long* out) {
  int fd = open("/proc/self/task", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) return -1;
  alignas(8) static char buf[16384];
  int n = 0;
  while (n >= 0) {
    long got = syscall(SYS_getdents64, fd, buf, sizeof(buf));
    if (got < 0 && errno == EINTR) continue;
    if (got <= 0) {
      if (got < 0) n = -1;
      break;
    }
    for (long off = 0; off < got;) {
      auto* d = (struct dirent64*)(buf + off);
      off += d->d_reclen;
      long tid = 0;
      for (const char* c = d->d_name; *c >= '0' && *c <= '9'; c++) tid = tid * 10 + (*c - '0');
      if (tid <= 0) continue;
      if (n == kMaxTasks) {
        n = -2;
        break;
      }
      out[n++] = tid;
    }
  }
  close(fd);
  if (n > 0) sort_tids(out, n);
  return n;
}

// The listing skips a thread when the one it stopped at exits between two reads
// of the directory: list until two listings agree.
static int list_tasks(void) {
  int n = list_tasks_once(g_tasks);
  for (int tries = 0; n >= 0 && tries < 10; tries++) {
    int m = list_tasks_once(g_tasks2);
    if (m == n && memcmp(g_tasks, g_tasks2, n * sizeof(long)) == 0) break;
    n = m;
    if (n > 0) memcpy(g_tasks, g_tasks2, n * sizeof(long));
  }
  return n;
}

static bool is_registered(long tid) {
  int lo = 0, hi = g_nregistered;
  while (lo < hi) {
    int mid = (lo + hi) / 2;
    if (g_registered[mid] < tid)
      lo = mid + 1;
    else
      hi = mid;
  }
  return lo < g_nregistered && g_registered[lo] == tid;
}

// Is the task a zombie (or dead)? A zombie is listed, and takes signals, but runs
// no handler: the main thread after pthread_exit, till the process ends; another
// thread only while a tracer (gdb, strace) has not reaped it.
static bool task_is_zombie(long tid) {
  char path[64], buf[512];
  snprintf(path, sizeof(path), "/proc/self/task/%ld/stat", tid);
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0) return false;
  buf[n] = '\0';
  const char* paren = strrchr(buf, ')');  // the name may hold one
  if (!paren || paren[1] != ' ') return false;
  return paren[2] == 'Z' || paren[2] == 'X' || paren[2] == 'x';
}

void alaska::barrier::fork_prepare(void) {
  pthread_mutex_lock(&barrier_lock);
  alaska::thread_tracking::threads().lock_thread_creation();
}

void alaska::barrier::fork_parent(void) {
  alaska::thread_tracking::threads().unlock_thread_creation();
  pthread_mutex_unlock(&barrier_lock);
}

// The other threads are gone: their registry entries and slots with them. This
// thread has a new tid. No barrier is open (fork_prepare waited for any to end).
void alaska::barrier::fork_child(void) {
  alaska::thread_tracking::threads().forget_all_but_self_locked();
  alaska::thread_tracking::threads().unlock_thread_creation();
  if (alaska::thread_tracking::my_state.tid) alaska::thread_tracking::my_state.tid = syscall(SYS_gettid);
  memset(g_untracked, 0, sizeof(g_untracked));
  __atomic_store_n(&g_untracked_hi, 0, __ATOMIC_RELEASE);
  g_nregistered = 0;
  barrier_open_epoch = 0;
  pthread_mutex_unlock(&barrier_lock);
}

bool alaska::barrier::only_a_dead_main_left(void) {
  long me = syscall(SYS_gettid), pid = getpid();
  if (me == pid) return false;
  pthread_mutex_lock(&barrier_lock);  // the listing's buffers are the barrier's
  int n = list_tasks();
  bool alone = n == 2 && g_tasks[0] == (pid < me ? pid : me) && g_tasks[1] == (pid < me ? me : pid);
  pthread_mutex_unlock(&barrier_lock);
  return alone && task_is_zombie(pid);
}


// Barrier `e` lists thread `u` (it must stop).
static void untracked_enlist(Untracked* u, int e) {
  u->st.join_status = ALASKA_JOIN_REASON_NOT_JOINED;
  u->gone = false;
  u->zombie = u->zombie && u->tid == getpid();
  __atomic_store_n(&u->epoch, e, __ATOMIC_RELEASE);
}

// The slot's thread is new: what is known of the last one is not of it.
static void untracked_reset(Untracked* u, long tid) {
  u->st = AlaskaThreadState{};
  u->st.tid = tid;
  u->zombie = false;
  u->lo = u->hi = u->tp_hi = u->at = 0;
}

static Untracked* untracked_claim(long tid, int e) {
  Untracked* u = nullptr;
  for (int i = 0; i < g_untracked_hi && !u; i++)
    if (g_untracked[i].tid == 0) u = &g_untracked[i];
  bool fresh = u == nullptr;
  if (fresh) {
    if (g_untracked_hi == kMaxUntracked) return nullptr;
    u = &g_untracked[g_untracked_hi];
  }
  untracked_reset(u, tid);
  untracked_enlist(u, e);
  __atomic_store_n(&u->tid, tid, __ATOMIC_RELEASE);
  if (fresh) __atomic_store_n(&g_untracked_hi, g_untracked_hi + 1, __ATOMIC_RELEASE);
  return u;
}

// Barrier `e` takes part with every thread of the process that is neither
// registered nor this one. Its first listing also lets go of the slots of threads
// that have left the process. Returns how many threads it added, -1 if the threads
// cannot be listed, -2 if they do not fit, -3 if /proc is another pid namespace's.
static int untracked_discover(int e, bool first) {
  if (first) {
    g_nregistered = 0;
    alaska::thread_tracking::threads().for_each_locked([](auto, AlaskaThreadState* s) {
      if (g_nregistered < kMaxTasks) g_registered[g_nregistered++] = s->tid;
    });
    sort_tids(g_registered, g_nregistered);
  }
  int n = list_tasks();
  if (n < 0) return n;
  long me = syscall(SYS_gettid);
  // A /proc of another pid namespace (unshare -p without a /proc of its own) lists
  // tids that tgkill and gettid do not know: then this thread is not among them.
  bool mine = false;
  for (int i = 0; i < n && !mine; i++) mine = g_tasks[i] == me;
  if (!mine) return -3;
  // The first listing lets go of the slots of threads that have left first, so
  // that a table full of them does not fail the barrier.
  auto listed = [&](long tid) {
    int lo = 0, hi = n;
    while (lo < hi) {
      int mid = (lo + hi) / 2;
      if (g_tasks[mid] < tid)
        lo = mid + 1;
      else
        hi = mid;
    }
    return lo < n && g_tasks[lo] == tid;
  };
  for (int j = 0; first && j < g_untracked_hi; j++) {
    Untracked* u = &g_untracked[j];
    if (u->tid == 0 || listed(u->tid)) continue;
    if (syscall(SYS_tgkill, getpid(), u->tid, 0) != 0 && errno == ESRCH)
      __atomic_store_n(&u->tid, 0, __ATOMIC_RELEASE);
  }
  int added = 0;
  for (int i = 0; i < n; i++) {
    long tid = g_tasks[i];
    if (tid == me || is_registered(tid)) continue;
    Untracked* u = nullptr;
    for (int j = 0; j < g_untracked_hi && !u; j++)
      if (g_untracked[j].tid == tid) u = &g_untracked[j];
    // Gone (ESRCH), or a zombie a tracer has reaped since, and listed again: the
    // tid is a new thread's, which a running thread made meanwhile (in this barrier
    // or since the last). It must stop too, and is said of as itself.
    bool reaped = u && u->zombie && u->tid != getpid() && !task_is_zombie(tid);
    if (u && (u->gone || reaped))
      untracked_reset(u, tid);
    else if (u && u->epoch == e)
      continue;
    if (u)
      untracked_enlist(u, e);
    else if (!untracked_claim(tid, e))
      return -2;
    added++;
  }
  if (!first) return added;
  // Not listed and not let go above: the listing missed it, alive. (A registered
  // thread keeps its slot, unlisted, as a thread in this handler from an earlier
  // barrier may use it.)
  for (int j = 0; j < g_untracked_hi; j++) {
    Untracked* u = &g_untracked[j];
    if (u->tid == 0 || u->epoch == e || is_registered(u->tid) || u->tid == me) continue;
    untracked_enlist(u, e);
    added++;
  }
  return added;
}

// Signal each thread of barrier `e` that has not joined. One that has left the
// process is not waited for, nor a zombie. Returns whether any is still to join;
// `abort` if one asked the barrier to.
static bool untracked_signal(int e, int retries, bool& abort) {
  bool waiting = false;
  pid_t pid = getpid();
  for (int i = 0; i < g_untracked_hi; i++) {
    Untracked* u = &g_untracked[i];
    if (u->tid == 0 || u->epoch != e || u->gone || u->zombie) continue;
    if (__atomic_load_n(&u->st.joined_epoch, __ATOMIC_ACQUIRE) == e) {
      if (u->st.join_status == ALASKA_JOIN_REASON_ABORT) abort = true;
      continue;
    }
    if (retries == 3 && task_is_zombie(u->tid)) {
      u->zombie = true;
      continue;
    }
    if (retries < 1000 && syscall(SYS_tgkill, pid, u->tid, SIGUSR2) != 0 && errno == ESRCH) {
      u->gone = true;
      continue;
    }
    waiting = true;
  }
  return waiting;
}

// rv_release's: has every thread that joined barrier `e` left it?
static bool untracked_all_left(int e) {
  for (int i = 0; i < g_untracked_hi; i++) {
    Untracked* u = &g_untracked[i];
    if (u->tid == 0 || u->epoch != e) continue;
    if (__atomic_load_n(&u->st.joined_epoch, __ATOMIC_ACQUIRE) == e &&
        __atomic_load_n(&u->st.left_epoch, __ATOMIC_ACQUIRE) != e)
      return false;
  }
  return true;
}

// The readable mappings of /proc/self/maps, by system calls (stdio allocates, and
// a stopped thread may hold its locks): fn(lo, hi) for each. False if unreadable.
template <typename Fn>
static bool for_each_mapping(Fn fn) {
  int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  static char buf[8192];
  size_t have = 0;
  bool skip = false;  // in the rest of a line longer than buf
  while (true) {
    ssize_t got = read(fd, buf + have, sizeof(buf) - have);
    if (got < 0 && errno == EINTR) continue;
    if (got <= 0) break;
    have += got;
    char *p = buf, *end = buf + have;
    while (char* nl = (char*)memchr(p, '\n', end - p)) {
      if (!skip) {
        // "lo-hi rwxp ..."
        auto hex = [](char*& c) {
          uintptr_t v = 0;
          for (;; c++) {
            int d = *c >= '0' && *c <= '9' ? *c - '0' : *c >= 'a' && *c <= 'f' ? *c - 'a' + 10 : -1;
            if (d < 0) return v;
            v = v * 16 + d;
          }
        };
        char* c = p;
        uintptr_t lo = hex(c), hi = 0;
        if (*c++ == '-') {
          hi = hex(c);
          if (*c == ' ' && c[1] == 'r' && lo < hi) fn(lo, hi);
        }
      }
      skip = false;
      p = nl + 1;
    }
    have = end - p;
    memmove(buf, p, have);
    if (have == sizeof(buf)) {  // a line longer than buf: its start was not parsed
      skip = true;
      have = 0;
    }
  }
  close(fd);
  return true;
}

static bool readable(uintptr_t lo, uintptr_t hi) {
  uintptr_t at = lo;  // readable up to here; the mappings come in order
  for_each_mapping([&](uintptr_t a, uintptr_t b) {
    if (a <= at && at < b) at = b;
  });
  return at >= hi;
}

// Does process_vm_readv work here? Not under a seccomp policy that forbids it:
// then each barrier reads the maps again, and scans with the world stopped.
static bool vm_readv_ok(void) {
  static int ok = -1;
  if (ok >= 0) return ok;
  long probe = 1, got = 0;
  struct iovec local = {&got, sizeof(got)}, remote = {&probe, sizeof(probe)};
  ok = process_vm_readv(syscall(SYS_gettid), &local, 1, &remote, 1, 0) == sizeof(got) && got == 1;
  if (!ok) {
    static const char msg[] =
        "alaska: process_vm_readv is not permitted (a seccomp policy?), so each barrier reads "
        "/proc/self/maps again for the threads not made through alaska's pthread_create, and "
        "takes longer (allow process_vm_readv)\n";
    (void)!write(STDERR_FILENO, msg, sizeof(msg) - 1);
  }
  return ok;
}

// Scan [lo, hi) of a stack through process_vm_readv, a page per iovec: where the
// memory is not mapped as it was when the bounds were found, the read stops short
// (at the end of the readable memory above lo) instead of faulting. False then:
// the rest of the stack was not scanned.
static bool scan_foreign(uintptr_t lo, uintptr_t hi, bool present, bool hold) {
  static constexpr size_t kPage = 4096, kVecs = 16;
  static void* buf[kPage * kVecs / sizeof(void*)];
  // This thread's tid, not the pid: a main thread that called pthread_exit is a
  // zombie with no memory to read.
  pid_t pid = syscall(SYS_gettid);
  lo &= ~(uintptr_t)(sizeof(void*) - 1);
  while (lo < hi) {
    struct iovec local = {buf, 0}, remote[kVecs];
    size_t nv = 0;
    for (uintptr_t a = lo; a < hi && nv < kVecs; nv++) {
      uintptr_t b = (a & ~(kPage - 1)) + kPage;
      if (b > hi) b = hi;
      remote[nv] = {(void*)a, b - a};
      local.iov_len += b - a;
      a = b;
    }
    ssize_t got = process_vm_readv(pid, &local, 1, remote, nv, 0);
    if (got <= 0) return false;
    scan_range(buf, (char*)buf + (got & ~(ssize_t)(sizeof(void*) - 1)), present, hold);
    if ((size_t)got < local.iov_len) return false;
    lo += got;
  }
  return true;
}

// With the world stopped: scan the stack and registers of each thread barrier `e`
// stopped through a slot.
static void untracked_scan(int e) {
  bool present = present_scanning(), hold = kBarrierHolds;
  if (!present && !hold) return;
  bool vm = vm_readv_ok(), resolve = false;
  for (int i = 0; i < g_untracked_hi; i++) {
    Untracked* u = &g_untracked[i];
    if (u->tid == 0 || u->epoch != e || u->gone) continue;
    if (__atomic_load_n(&u->st.joined_epoch, __ATOMIC_ACQUIRE) != e) continue;
    if (!vm || u->at != u->self || u->sp < u->lo || u->sp >= u->hi) {
      u->lo = u->hi = u->tp_hi = u->at = 0;  // at 0: to be found
      resolve = true;
    }
  }
  if (resolve) {
    for_each_mapping([&](uintptr_t lo, uintptr_t hi) {
      for (int i = 0; i < g_untracked_hi; i++) {
        Untracked* u = &g_untracked[i];
        if (u->tid == 0 || u->epoch != e || u->gone || u->at != 0) continue;
        if (__atomic_load_n(&u->st.joined_epoch, __ATOMIC_ACQUIRE) != e) continue;
        if (u->sp >= lo && u->sp < hi) {
          u->lo = lo;
          u->hi = hi;
        }
        if (u->self >= lo && u->self < hi) u->tp_hi = hi;
      }
    });
    for (int i = 0; i < g_untracked_hi; i++)
      if (g_untracked[i].at == 0) g_untracked[i].at = g_untracked[i].self;
  }
  for (int i = 0; i < g_untracked_hi; i++) {
    Untracked* u = &g_untracked[i];
    if (u->tid == 0 || u->epoch != e || u->gone) continue;
    if (__atomic_load_n(&u->st.joined_epoch, __ATOMIC_ACQUIRE) != e) continue;
    const char* why = nullptr;
    uintptr_t top =
        u->hi ? stack_top_of(u->sp, u->self, u->hi, u->tp_hi, !tp_shared(u->self, &u->st, e)) : 0;
    if (top == 0)
      why = kNoMapping;
    else if (top - u->sp > kMaxStackScan)
      why = kTooBig;
    if (why) {
      if (present) present_scan_cannot(u->tid, why);
      if (hold) holds_cannot(u->tid, why);
      continue;
    }
    uintptr_t lo = u->sp - kRedZone < u->lo ? u->lo : u->sp - kRedZone;
    for (int r = 0; r < kRegs; r++)
      scan_word((void*)u->regs[r], present, hold);
    bool whole;
    if (vm) {
      whole = scan_foreign(lo, top, present, hold);
    } else {
      whole = readable(lo, top);
      if (whole) scan_range((void*)lo, (void*)top, present, hold);
    }
    if (!whole) {
      // Part of it cannot be read (unmapped or mprotect'ed since its mapping was
      // found): the rest was not scanned. Next time, find its mapping again.
      u->lo = u->hi = u->tp_hi = 0;
      if (present) present_scan_cannot(u->tid, kUnreadable);
      if (hold) holds_cannot(u->tid, kUnreadable);
    }
  }
}

static bool tp_shared(uintptr_t tp, const AlaskaThreadState* self, int e) {
  bool shared = self != &alaska::thread_tracking::my_state && tp == (uintptr_t)pthread_self();
  alaska::thread_tracking::threads().for_each_locked([&](auto, AlaskaThreadState* s) {
    if (s != self && s->tp == tp) shared = true;
  });
  for (int i = 0; i < g_untracked_hi && !shared; i++) {
    Untracked* u = &g_untracked[i];
    if (u->tid == 0 || u->epoch != e || u->gone || &u->st == self) continue;
    if (__atomic_load_n(&u->st.joined_epoch, __ATOMIC_ACQUIRE) == e && u->self == tp) shared = true;
  }
  return shared;
}

// The orchestrator's own stack, when it never registered: from `sp_lo` to its
// top. The world is not stopped: only through process_vm_readv. False if that
// cannot be.
static bool scan_own_untracked(void* sp_lo, bool present, bool hold) {
  uintptr_t sp = (uintptr_t)sp_lo, tp = (uintptr_t)pthread_self(), hi = 0, tp_hi = 0;
  if (!vm_readv_ok()) return false;
  for_each_mapping([&](uintptr_t lo, uintptr_t end) {
    if (sp >= lo && sp < end) hi = end;
    if (tp >= lo && tp < end) tp_hi = end;
  });
  bool own = !tp_shared(tp, &alaska::thread_tracking::my_state, 0);
  uintptr_t top = hi ? stack_top_of(sp, tp, hi, tp_hi, own) : 0;
  if (top == 0 || top - sp > kMaxStackScan) return false;
  return scan_foreign(sp, top, present, hold);
}

// The threads cannot be listed: those not made through alaska's pthread_create
// are not stopped, so the GC and compaction must do nothing. Says so once per cause.
static void untracked_cannot(int why) {
  __atomic_store_n(&g_holds_incomplete, 1, __ATOMIC_RELEASE);
#if ALASKA_ENABLE_REFCOUNT
  __atomic_store_n(&g_present_incomplete, 1, __ATOMIC_RELEASE);
#endif
  static int said[3];  // once per cause
  if (__atomic_exchange_n(&said[-why - 1], 1, __ATOMIC_RELAXED)) return;
  char msg[300];
  int n = why == -1
              ? snprintf(msg, sizeof(msg),
                    "alaska: /proc/self/task cannot be read, so threads not made through "
                    "alaska's pthread_create are not stopped by a barrier: the GC and "
                    "compaction do nothing (mount /proc)\n")
          : why == -3
              ? snprintf(msg, sizeof(msg),
                    "alaska: /proc does not describe this process's threads (another pid "
                    "namespace?), so threads not made through alaska's pthread_create are "
                    "not stopped by a barrier: the GC and compaction do nothing (mount a "
                    "/proc of this pid namespace)\n")
              : snprintf(msg, sizeof(msg),
                    "alaska: too many threads for a barrier (over %d not made through "
                    "alaska's pthread_create, or over %d in all): barriers fail (raise "
                    "kMaxUntracked or kMaxTasks in rt/barrier.cpp)\n",
                    kMaxUntracked, kMaxTasks);
  if (n > 0) (void)!write(STDERR_FILENO, msg, n);
}


static bool might_be_handle(void* possible_handle) {
  alaska::Mapping* m = alaska::Mapping::from_handle_safe(possible_handle);
  return m != nullptr;
}


static ck::mutex dump_lock;

static bool in_might_block_function(uintptr_t start_addr) {
  void* buffer[512];

  int depth = backtrace(buffer, 512);
  dump_lock.lock();
  bool found_start = false;
  for (int i = 0; i < depth; i++) {
    auto addr = (uintptr_t)buffer[i];
    if (addr == start_addr) {
      found_start = true;
    }
    if (!found_start) continue;

    const char* msg = "\e[33m(unmanaged)\e[0m";

    for (auto [start, end] : managed_blob_text_regions) {
      if (addr >= start && addr < end) {
        // red
        msg = "\e[31m(managed)\e[0m";
        break;
      }
    }
    if (pin_map.contains(addr)) {
      // green
      msg = "\e[32m(managed)\e[0m";
    }

    printf("%016lx %s\n", (uintptr_t)buffer[i], msg);
  }
  printf("\n");

  dump_lock.unlock();


  for (int i = 0; i < depth; i++) {
    if (block_rets.contains((uintptr_t)buffer[i])) {
      return true;
    }
  }

  return false;
}

// A participant in barrier `e`: commit its state, sleep until the orchestrator
// releases the world, clean up.
static void participant_join_and_leave(AlaskaThreadState* self, int e) {
  __atomic_store_n(&self->joined_epoch, e, __ATOMIC_RELEASE);
  rv_park(e);
  __atomic_store_n(&self->left_epoch, e, __ATOMIC_RELEASE);
}


void dump_thread_states(void) {
  struct info* pos;
  alaska::thread_tracking::threads().for_each_locked([&](auto thread, AlaskaThreadState* state) {
    switch (state->join_status) {
      case ALASKA_JOIN_REASON_NOT_JOINED:
        printf("\e[41m! ");  // a thread will need to be interrupted (out to lunch)
        break;

      case ALASKA_JOIN_REASON_SIGNAL:
        printf("\e[41m. ");  // a thread will need to be interrupted (out to lunch)
        break;

      case ALASKA_JOIN_REASON_SAFEPOINT:
        printf("\e[42m. ");  // a thread will join a barrier (not out to lunch)
        break;

      case ALASKA_JOIN_REASON_ORCHESTRATOR:
        printf("\e[44m. ");  // a thread will join a barrier (not out to lunch)
        break;
    }
  });
  printf("\e[0m");
}



// A line of a task's /proc file, by system calls (no stdio: a stopped thread may
// hold its locks): the text after `key` in /proc/self/task/<tid>/<file>, or null.
static const char* task_proc_line(long tid, const char* file, const char* key, char* buf,
                                  size_t size) {
  char path[64];
  snprintf(path, sizeof(path), "/proc/self/task/%ld/%s", tid, file);
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return nullptr;
  ssize_t n = read(fd, buf, size - 1);
  close(fd);
  if (n <= 0) return nullptr;
  buf[n] = '\0';
  const char* at = strstr(buf, key);
  return at ? at + strlen(key) : nullptr;
}

// Does the thread block the barrier's signal (SigBlk in its status)?
static bool task_blocks_usr2(long tid) {
  char buf[4096];
  const char* c = task_proc_line(tid, "status", "\nSigBlk:", buf, sizeof(buf));
  if (!c) return false;
  while (*c == ' ' || *c == '\t') c++;
  unsigned long long mask = 0;
  for (;; c++) {
    int d = *c >= '0' && *c <= '9' ? *c - '0' : *c >= 'a' && *c <= 'f' ? *c - 'a' + 10 : -1;
    if (d < 0) break;
    mask = mask * 16 + d;
  }
  return (mask >> (SIGUSR2 - 1)) & 1;
}

// A failed barrier: name each thread that did not stop, once per thread, with
// its name (a library's helper thread is not the program's to change). With
// `blocked_only`, those that block the barrier's signal. write(2), not stdio: a
// thread that joined may have stopped inside stdio.
static void say_not_stopped(AlaskaThreadState* state, int epoch, bool blocked_only) {
  if (__atomic_load_n(&state->joined_epoch, __ATOMIC_ACQUIRE) == epoch) return;
  if (state->said_no_stop) return;
  if (blocked_only && (state->blocked_epoch != epoch || state->blocked_looks < 2)) return;
  state->said_no_stop = true;
  char comm[32] = "?", *nl;
  if (task_proc_line(state->tid, "comm", "", comm, sizeof(comm)) && (nl = strchr(comm, '\n')))
    *nl = '\0';
  char msg[400];
  int n = snprintf(msg, sizeof(msg),
      "alaska: thread %ld (%s) did not stop for a barrier: it blocks SIGUSR2 (often a "
      "library's helper thread: timers, AIO) or sits in a long no-stop region; the GC and "
      "compaction are paused while it does not answer\n",
      state->tid, comm);
  if (n > 0) (void)!write(STDERR_FILENO, msg, n);
}

static void say_not_stopped(int epoch, bool blocked_only) {
  alaska::thread_tracking::threads().for_each_locked([&](auto thread, AlaskaThreadState* state) {
    if (state != &alaska::thread_tracking::my_state) say_not_stopped(state, epoch, blocked_only);
  });
  for (int i = 0; i < g_untracked_hi; i++) {
    Untracked* u = &g_untracked[i];
    if (u->tid != 0 && u->epoch == epoch && !u->gone && !u->zombie)
      say_not_stopped(&u->st, epoch, blocked_only);
  }
}

// A look, in barrier `e`, at a thread that has not come: does it block the signal?
// Two looks in a row that say so: it would not come within the second either.
// A thread in the handler also shows SIGUSR2 blocked (the handler masks it): one
// that has arrived is not looked at. Returns whether it has blocked at two looks.
static bool look_blocks_usr2(AlaskaThreadState* state, int e) {
  if (__atomic_load_n(&state->arrived_epoch, __ATOMIC_ACQUIRE) == e) return false;
  if (!task_blocks_usr2(state->tid) ||
      __atomic_load_n(&state->arrived_epoch, __ATOMIC_ACQUIRE) == e) {
    state->blocked_looks = 0;
    return false;
  }
  if (state->blocked_epoch != e) {
    state->blocked_epoch = e;
    state->blocked_looks = 0;
  }
  return ++state->blocked_looks >= 2;
}

// Does a thread that has not come to barrier `e` block its signal, at this look and
// the one before (90 ms apart)? It would not come in the second either: fail now,
// not after a second with the world stopped. One that blocks it for a while
// (posix_spawn waiting for its child to exec, a library's critical section) has
// unblocked it by the second look; one that blocks it just after a look is caught
// by the second. A thread that has become a zombie is not waited for.
static bool one_blocks_usr2(int e) {
  bool found = false;
  alaska::thread_tracking::threads().for_each_locked([&](auto thread, AlaskaThreadState* state) {
    if (state == &alaska::thread_tracking::my_state) return;
    if (look_blocks_usr2(state, e)) found = true;
  });
  for (int i = 0; i < g_untracked_hi; i++) {
    Untracked* u = &g_untracked[i];
    if (u->tid == 0 || u->epoch != e || u->gone || u->zombie) continue;
    if (__atomic_load_n(&u->st.joined_epoch, __ATOMIC_ACQUIRE) == e) continue;
    if (task_is_zombie(u->tid))
      u->zombie = true;
    else if (look_blocks_usr2(&u->st, e))
      found = true;
  }
  return found;
}

// A participant asked the barrier to abort. write(2), not printf: a stopped
// thread may hold stdout's lock.
static void say_abort(void) {
  static const char msg[] = "alaska: barrier aborted: a thread stopped where it cannot join\n";
  (void)!write(STDERR_FILENO, msg, sizeof(msg) - 1);
}

// Set from the start of begin() to the end of end(): this thread is stopping the
// world, or has stopped it. Initial-exec: liballocs reads it from a trap handler.
static __attribute__((tls_model("initial-exec"))) thread_local bool stopping_the_world = false;

extern "C" __attribute__((visibility("default"))) int alaska_world_stopped_by_me(void) {
  return stopping_the_world;
}

bool alaska::barrier::begin(void) {
  stopping_the_world = true;
  // Pseudocode:
  //
  // function begin():
  //   patch();
  //   while not everyone_joined():
  //      usleep(n);
  //      for thread in threads:
  //        if not thread->joined:
  //          signal(thread);
  //   synch();


  // Take locks so nobody else tries to signal a barrier.
  pthread_mutex_lock(&barrier_lock);
  alaska::thread_tracking::threads().lock_thread_creation();



  auto num_threads = alaska::thread_tracking::threads().num_threads();
#if 0
  alaska::printf("Barrier begin from %lx:\n", pthread_self());
  alaska::printf("  num threads: %lu\n", num_threads);

  printf("  threads:\n");
  alaska::thread_tracking::threads().for_each_locked([](auto thread, AlaskaThreadState* state) {
    alaska::printf("  - %lx %p %d\n", thread, state, state->join_status);
  });
#endif


  // First, mark everyone as *not* in the barrier.
  alaska::thread_tracking::threads().for_each_locked([](auto thread, AlaskaThreadState* state) {
    state->join_status = ALASKA_JOIN_REASON_NOT_JOINED;
  });

  // Mark the orch thread (us) as joined
  alaska::thread_tracking::my_state.join_status = ALASKA_JOIN_REASON_ORCHESTRATOR;

  // Before anyone is signalled: participants mark and hold as they join.
  present_scan_begin();
  holds_begin();
  scan_own(present_scanning(), kBarrierHolds);

  // dev-rc: every thread of the process takes part, registered or not (see
  // "Threads that never registered").
  int epoch = __atomic_load_n(&rv_epoch, __ATOMIC_RELAXED) + 1;
  int listed = untracked_discover(epoch, true);
  if (listed < 0) untracked_cannot(listed);

  // Open the barrier: from here an arriving participant parks.
  __atomic_store_n(&rv_epoch, epoch, __ATOMIC_RELEASE);
  barrier_open_epoch = epoch;

  // now, patch the threads!
  patchSignal();
  int retries = 0;
  int signals_sent = 0;

  bool success = listed != -2;
  bool aborted = false;

  // Signal every thread that has not joined this barrier, every millisecond (a
  // thread in a no-stop region stops as its region ends), until all have joined or
  // a second has passed.
  while (listed != -2) {
    bool sent_signal = false;

    alaska::thread_tracking::threads().for_each_locked([&](auto thread, auto* state) {
      if (state == &alaska::thread_tracking::my_state) return;
      if (__atomic_load_n(&state->joined_epoch, __ATOMIC_ACQUIRE) != epoch) {
        if (retries < 1000) pthread_kill(thread, SIGUSR2);
        sent_signal = true;
        signals_sent++;
      } else if (state->join_status == ALASKA_JOIN_REASON_ABORT) {
        aborted = true;
      }
    });
    bool abort = false;
    if (untracked_signal(epoch, retries, abort)) sent_signal = true;
    if (abort) aborted = true;
    // dev-rc: said once, and the barrier ends now: it cannot succeed, and waiting
    // out the second kept the world half stopped and said it on every pass.
    if (aborted) {
      success = false;
      say_abort();
      break;
    }
    bool relisted = false;
    if (!sent_signal) {
      // Every listed thread has stopped: one it made before it stopped is listed now.
      int more = listed == -1 || listed == -3 ? 0 : untracked_discover(epoch, false);
      if (more < 0) untracked_cannot(more);
      if (more == -2) success = false;
      if (more <= 0) break;
      // Signal them at once. The round counts toward the second all the same: no
      // listing, however it changes, keeps the barrier going.
      relisted = true;
    }
    if (retries % 90 == 10 && one_blocks_usr2(epoch)) {
      success = false;
      say_not_stopped(epoch, true);
      break;
    }
    if (retries++ >= 1000) {
      // Not everyone arrived: nothing may run with a thread still going. Release
      // the ones that did; with_barrier skips the callback.
      success = false;
      say_not_stopped(epoch, false);
      break;
    }
    if (!relisted) usleep(1000);  // lazy optimization
  }

  if (success) {
    untracked_scan(epoch);
    present_scan_stopped();
  }

  (void)signals_sent;
  (void)num_threads;

  if (!success) {
    rv_release(epoch);
    barrier_open_epoch = 0;
  }
  return success;
}




void alaska::barrier::end(void) {
  patchNop();
  if (barrier_open_epoch != 0) {
    rv_release(barrier_open_epoch);
    barrier_open_epoch = 0;
  }
  present_scan_end();

  // Unlock all the locks we took.
  alaska::thread_tracking::threads().unlock_thread_creation();
  pthread_mutex_unlock(&barrier_lock);
  stopping_the_world = false;
}




void alaska_barrier(void) {
  // alaska::service::barrier();
}


// Initial-exec, as all the handler's TLS: a thread made before libalaska was
// loaded would reach a dynamic one through __tls_get_addr, which may allocate.
static __attribute__((tls_model("initial-exec"))) thread_local bool invalid_state_abort = false;

// The interrupted code's errno, put back on every return: the handler's system
// calls (the futex wait, sigaction) may set it.
struct SavedErrno {
  int saved = errno;
  ~SavedErrno() { errno = saved; }
};

static void alaska_barrier_signal_handler(int sig, siginfo_t* info, void* ptr) {
  SavedErrno saved_errno;
  // No barrier open: a signal that outlived the barrier it was for.
  int epoch = __atomic_load_n(&rv_epoch, __ATOMIC_ACQUIRE);
  if ((epoch & 1) == 0) return;

  // dev-rc: a thread that never registered takes part through the slot this
  // barrier listed it in; a registered one through its own state. Any other (made
  // since the listing) is signalled again once listed.
  Untracked* untracked = untracked_find(syscall(SYS_gettid), epoch);
  if (!untracked && alaska::thread_tracking::my_state.tid == 0) return;
  AlaskaThreadState* self = untracked ? &untracked->st : &alaska::thread_tracking::my_state;
  // It takes the signal: whatever its mask shows while it is in here (the handler
  // masks SIGUSR2), it does not block it (one_blocks_usr2).
  __atomic_store_n(&self->arrived_epoch, epoch, __ATOMIC_RELEASE);

  // In a no-stop region (see NoStop.hpp): not now, but as the region ends. The
  // orchestrator signals again meanwhile. (Only loads and gettid above: no lock.)
  if (sig == SIGUSR2 && alaska::no_stop_depth > 0) {
    alaska::no_stop_owed = 1;
    return;
  }
  alaska::no_stop_owed = 0;  // stopping now: the region's end need not

  ucontext_t* ucontext = (ucontext_t*)ptr;
  uintptr_t return_address = 0;

#if defined(__amd64__)
  return_address = ucontext->uc_mcontext.gregs[REG_RIP];
#elif defined(__aarch64__)
  return_address = ucontext->uc_mcontext.pc;
#elif defined(__riscv)
  return_address = ucontext->uc_mcontext.__gregs[REG_PC];
#endif

  auto state = get_stack_state(return_address);

  switch (state) {
    case StackState::ManagedUntracked:
      // If we interrupted in managed code, but it wasn't at a poll point,
      // we need to return back to the thread so it can hit a poll.


      // First, though, we need to wait for the patches to be done.
      // while (!patches_done) {
      // }

      for (auto [start, end] : managed_blob_text_regions) {
        __builtin___clear_cache((char*)start, (char*)end);
      }

      {
        // write(2), not printf: the interrupted code may hold stdout's lock. To
        // stderr, once: never the program's stdout.
        static int said = 0;
        if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) {
          char msg[160];
          int n = snprintf(msg, sizeof(msg),
              "alaska: a thread stopped in compiled code away from a safepoint (pc 0x%zx, "
              "signal %d); said once\n",
              return_address, sig);
          if (n > 0) (void)!write(STDERR_FILENO, msg, n);
        }
      }
      if (sig == SIGILL) {
        self->join_status = ALASKA_JOIN_REASON_ABORT;
        break;
      }
      if (not invalid_state_abort) {
        invalid_state_abort = true;
        return;
      }
      self->join_status = ALASKA_JOIN_REASON_ABORT;
      invalid_state_abort = false;
      break;

    case StackState::ManagedTracked:
      // it's possible to be at a managed poll point *and* get interrupted
      // through SIGUSR2
      self->join_status = ALASKA_JOIN_REASON_SAFEPOINT;
      break;

    case StackState::Unmanaged:
      assert(sig == SIGUSR2 && "Unmanaged code got into the barrier handler w/ the wrong signal");
      self->join_status = ALASKA_JOIN_REASON_SIGNAL;
      break;
  }

  invalid_state_abort = false;

  void* sp_lo = nullptr;
#if defined(__amd64__)
  // Conservatively mark this thread's stack+register handles present, and hold
  // what they point into (before joining, so all marks are committed before the
  // callback runs).
  // x86-64 SysV red zone: a leaf function may keep live values -- including
  // handles -- in the 128 bytes BELOW RSP without moving RSP, and the kernel
  // preserves the interrupted thread's red zone across signal delivery, so the
  // scan starts below it. Within the mapped stack, so this never faults.
  // dev-rc: a thread that never registered has no stack top on record: it leaves
  // where it stopped for the orchestrator, which scans it (untracked_scan).
  if (untracked) {
    untracked->sp = ucontext->uc_mcontext.gregs[REG_RSP];
    untracked->self = (uintptr_t)pthread_self();
    for (int r = 0; r < kRegs; r++)
      untracked->regs[r] = ucontext->uc_mcontext.gregs[r];
  } else {
    sp_lo = (char*)ucontext->uc_mcontext.gregs[REG_RSP] - kRedZone;
    scan_self(sp_lo, ucontext);
  }
#endif

  // Simply join the barrier, then leave immediately. This
  // will deal with all the synchronization that needs done.
  participant_join_and_leave(self, epoch);

  clear_pending_signals();

  for (auto [start, end] : managed_blob_text_regions) {
    __builtin___clear_cache((char*)start, (char*)end);
  }
}



// Record this thread's stack top (highest address) once, at join, so the barrier
// can conservatively scan the thread's stack. Never from the signal handler:
// pthread_getattr_np allocates, and reads /proc for the main thread. (dev-rc: the
// handler's clear_pending_signals called it again whenever it had failed at join.)
static void record_stack_top(void) {
  if (alaska::thread_tracking::my_state.stack_top) return;
  pthread_attr_t attr;
  if (pthread_getattr_np(pthread_self(), &attr) != 0) return;
  void* addr = nullptr;
  size_t size = 0;
  if (pthread_attr_getstack(&attr, &addr, &size) == 0 && addr) {
    alaska::thread_tracking::my_state.stack_lo = addr;
    alaska::thread_tracking::my_state.stack_top = (char*)addr + size;
  }
  pthread_attr_destroy(&attr);
}

// A thread joins: its stack top and id, and the barrier's handlers.
static void join_init(void) {
  record_stack_top();
  if (!alaska::thread_tracking::my_state.tid)
    alaska::thread_tracking::my_state.tid = syscall(SYS_gettid);
  // dev-rc: how far glibc ends a thread's stack above its thread pointer, the
  // furthest seen (see stack_top_of). Only from a stack glibc made (it ends on a
  // page): one the program gave pthread_attr_setstack ends where it likes. Not
  // the main thread's: its thread pointer is not on its stack.
  uintptr_t tp = (uintptr_t)pthread_self(), top = (uintptr_t)alaska::thread_tracking::my_state.stack_top;
  alaska::thread_tracking::my_state.tp = tp;
  if (alaska::thread_tracking::my_state.tid != getpid() && top > tp && top - tp < 65536 &&
      (top & 4095) == 0) {
    uintptr_t seen = __atomic_load_n(&g_tcb_delta, __ATOMIC_RELAXED);
    while (seen < top - tp && !__atomic_compare_exchange_n(&g_tcb_delta, &seen, top - tp, true,
                                  __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
  }
  setup_signal_handlers();
}

// Async-signal-safe: the handler calls it.
static void setup_signal_handlers(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));

  // Block signals while we are in these signal handlers.
  sigemptyset(&sa.sa_mask);
  sigaddset(&sa.sa_mask, SIGILL);
  sigaddset(&sa.sa_mask, SIGUSR2);

  // Store siginfo (ucontext) on the stack of the signal
  // handlers (so we can grab the return address). dev-rc: SA_RESTART, as the
  // barrier now signals every thread 20 times a second: a read, accept, wait...
  // resumes instead of failing with EINTR. Sleeps (usleep, nanosleep, select with
  // a timeout) still return early, as Linux never restarts them.
  sa.sa_flags = SA_SIGINFO | SA_RESTART;
  // Go to the `barrier_signal_handler`
  sa.sa_sigaction = alaska_barrier_signal_handler;
  // Attach this action on two signals. Not in assert: under NDEBUG the first
  // SIGUSR2 would kill the process.
  if (sigaction(SIGILL, &sa, NULL) != 0 || sigaction(SIGUSR2, &sa, NULL) != 0) abort();
}


static void clear_pending_signals(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));

  // Ignoring a signal while it is pending will clear it's pending status. Only
  // SIGUSR2's (main-rc cc8f8e04): a SIGILL that another thread raises meanwhile --
  // a patched safepoint, a syscall libsystrap traps -- is fatal while ignored, and
  // liballocs' sigaction drops its chain to systrap's handler.
  sa.sa_handler = SIG_IGN;
  if (sigaction(SIGUSR2, &sa, NULL) != 0) abort();
  // Now, set them up again
  setup_signal_handlers();
}




// The calling thread runs only the runtime (the barrier thread): what its stack
// holds -- dead words of the last GC step, Mapping pointers among them -- is no
// root, and scanned it would keep garbage a barrier longer.
void alaska::barrier::holds_no_roots(void) { alaska::thread_tracking::my_state.holds_no_roots = true; }

// Register the CALLING thread as a barrier participant NOW (install its signal handler, record its
// stack top, add it to the registry). alaska_init calls this on the main thread BEFORE creating the
// periodic barrier thread, closing the startup race where the first barriers fired while the main
// thread was not yet registered -- so the barrier waited for nobody and reclaimed or moved the
// still-running main thread's objects. Idempotent: ThreadRegistry::join keys by pthread_self() and
// record_stack_top guards on a set top.
extern "C" void alaska_barrier_register_self(void) { alaska::thread_tracking::join(); }

// void alaska::barrier::add_self_thread(void) {
//   setup_signal_handlers();
//   alaska::thread_tracking::join();
//   alaska::thread_tracking::my_state.escaped = 0;
// }

// void alaska::barrier::remove_self_thread(void) { alaska::thread_tracking::leave(); }

/**
 * This function parses a stackmap emitted from LLVM and pushes all
 * the patch points to
 */
void parse_stack_map(uint8_t* t) {
  alaska::StackMapParser p(t);

  // Size the tables up front. A rehash frees every node, and the internal
  // allocator's first-fit freelist makes later inserts walk those chunks.
  int blockRetCount = 0;
  for (auto it = p.records_begin(); it != p.records_end(); it++) {
    if ((*it).getID() == 'B') blockRetCount++;
  }
  block_rets.ensure_capacity(blockRetCount);
  pin_map.ensure_capacity(p.getNumRecords());

  auto currFunc = p.functions_begin();
  size_t recordCount = 0;

  for (auto it = p.records_begin(); it != p.records_end(); it++) {
    auto record = *it;
    std::uintptr_t addr = currFunc->getFunctionAddress() + record.getInstructionOffset();
    if (++recordCount == currFunc->getRecordCount()) {
      currFunc++;
      recordCount = 0;
    }

    if (record.getID() == 'B') {
      block_rets.add(addr);
    }

    if (record.getID() == 'P') {
      // Apply the instruction patch
      auto* rip = (void*)(addr - ALASKA_PATCH_SIZE);

      PatchPoint p;
      p.pc = (inst_t*)rip;


      // X86:
#ifdef __amd64__
      // Byte pointer to the instruction.
      p.inst_sig = 0x0B'0F;
      // A 2 byte nop
      p.inst_nop = 0x90'66;
#endif

// Arm is way easier than x86...
#ifdef __aarch64__
      p.inst_nop = 0xd503201f;  // nop
      p.inst_sig = 0x00000000;  // udf #0
#endif


#ifdef __riscv
      p.inst_nop = 0x0001;  // nop
      p.inst_sig = 0x0000;  // unimp
#endif

      patchPoints.push(p);
    }
    if (record.getID() == 'P') {
      addr -= ALASKA_PATCH_SIZE;
    }

    PinSetInfo psi;
    psi.count = 0;

    for (std::uint16_t i = 3; i < record.getNumLocations(); i++) {
      auto l = record.getLocation(i);

      switch (l.getKind()) {
        case alaska::StackMapParser::LocationKind::Direct:
          psi.regNum = l.getDwarfRegNum();
          psi.offset = l.getOffset();
          break;

        case alaska::StackMapParser::LocationKind::Constant:
          psi.count = l.getSmallConstant();
          break;

        default:
          break;
      }
    }


    if (record.getID() == 'H') {
      printf("handle fault at 0x%lx lo:%d, loc:%d\n", addr, record.getNumLiveOuts(),
             record.getNumLocations());
      for (std::uint16_t i = 0; i < record.getNumLocations(); i++) {
        auto l = record.getLocation(i);

        switch (l.getKind()) {
          case alaska::StackMapParser::LocationKind::Direct: {
            auto regNum = l.getDwarfRegNum();
            auto offset = l.getOffset();
            printf(" direct: regnum = %d, offset = %d\n", regNum, offset);
            break;
          }

          case alaska::StackMapParser::LocationKind::Indirect: {
            auto regNum = l.getDwarfRegNum();
            auto offset = l.getOffset();
            printf(" indirect: regnum = %d, offset = %d\n", regNum, offset);
            break;
          }

          case alaska::StackMapParser::LocationKind::Constant: {
            auto constant = l.getSmallConstant();
            printf(" constant = %d\n", constant);
            break;
          }

          default:
            printf(" other\n");
            break;
        }
      }
    }


    psi.type = record.getID();
    pin_map[addr] = psi;
  }
  // exit(-1);


  patchNop();
}



// A blob is a unit of managed code: a program, or a shared library that may come
// (dlopen) and go (dlclose) while the barrier thread is running. Its constructor
// registers it here and its destructor unregisters it below. Both change tables
// that the orchestrator walks at the start and end of every barrier
// (patchSignal/patchNop), so both hold barrier_lock, which the orchestrator holds
// for the length of a barrier. (main-rc 5f3e235d)
void alaska_blob_init(struct alaska_blob_config* cfg) {
  pthread_mutex_lock(&barrier_lock);
  managed_blob_text_regions.push({cfg->code_start, cfg->code_end});

  // Not particularly safe, but we will ignore that for now.
  auto patch_page = (void*)((uintptr_t)cfg->code_start & ~0xFFF);
  size_t size = round_up(cfg->code_end - cfg->code_start, 4096);
  mprotect(patch_page, size + 4096, PROT_EXEC | PROT_READ | PROT_WRITE);

  if (cfg->stackmap) parse_stack_map((uint8_t*)cfg->stackmap);
  // for (auto& [addr, psi] : pin_map) {
  //   printf("Pin at %16zx: %u\n", addr, psi.count);
  // }
  // exit(-1);
  pthread_mutex_unlock(&barrier_lock);
}

// Forget a blob whose code is about to be unmapped. Without this the next barrier
// patches its safepoints all the same, and the write lands in memory that is no
// longer there: a SIGSEGV in the barrier thread, up to 50ms after the dlclose.
void alaska_blob_fini(struct alaska_blob_config* cfg) {
  const uintptr_t start = cfg->code_start, end = cfg->code_end;
  pthread_mutex_lock(&barrier_lock);

  for (int i = patchPoints.size() - 1; i >= 0; i--) {
    auto pc = (uintptr_t)patchPoints[i].pc;
    if (pc >= start && pc < end) patchPoints.remove(i);
  }
  for (int i = managed_blob_text_regions.size() - 1; i >= 0; i--) {
    if (managed_blob_text_regions[i].start == start && managed_blob_text_regions[i].end == end) {
      managed_blob_text_regions.remove(i);
    }
  }

  // The pin sets are keyed by patch site and the blocking-call set holds return
  // addresses, all inside the blob's text (a return address may be its very end).
  // Collect first: these tables are not to be changed while being walked.
  ck::vec<uintptr_t> gone;
  for (auto& entry : pin_map) {
    if (entry.key >= start && entry.key < end) gone.push(entry.key);
  }
  for (auto addr : gone) pin_map.remove(addr);
  gone.clear();
  for (auto addr : block_rets) {
    if (addr >= start && addr <= end) gone.push(addr);
  }
  for (auto addr : gone) block_rets.remove(addr);

  pthread_mutex_unlock(&barrier_lock);
}

extern "C" uint64_t alaska_barrier_poll() {
  // nop.
  return 0;
}

// The stub's __alaska_signal, the call a patched safepoint makes. (main-rc c03afcbe)
extern "C" void alaska_barrier_signal_join(void) { alaska_barrier_poll(); }
