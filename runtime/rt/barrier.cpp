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
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* for pthread_getattr_np */
#endif
#define UNW_LOCAL_ONLY
#include <libunwind.h>
#include <alaska/StackMapParser.h>
#include <alaska/config.h>


#include <dlfcn.h>

#include <alaska.h>
#include <alaska/utils.h>
#include <alaska/alaska.hpp>
#include <alaska/rt/barrier.hpp>
#include <alaska/Runtime.hpp>
#include <alaska/ThreadRegistry.hpp>
#include <alaska/gc_bitmaps.hpp>

#include <ck/lock.h>
#include <alaska/NoStop.h>
#include <ck/map.h>
#include <ck/set.h>
#include <ck/vec.h>
#include <ck/func.h>

#include <ucontext.h>
#include <execinfo.h>
#include <pthread.h>
#include <alaska/list_head.h>
#include <stdbool.h>
#include <sys/signal.h>
#include <sys/mman.h>
#include <string.h>
#include <errno.h>
#include <assert.h>
#include <stdlib.h>
#include <fcntl.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/uio.h>


// --- liballocs/systrap coordination -----------------------------------------
// When stackscan runs under liballocs, every libc syscall is trapped and emulated
// inside systrap's SIGILL handler; for blocking syscalls (sleep/futex/...) the
// thread is parked *inside* that handler. If our barrier SIGUSR2 interrupts such
// a thread and we unwind across the nested handler + kernel signal frames, we
// corrupt its resume state (observed as flaky SIGSEGV rip=0 / self-SIGPIPE /
// abort). systrap publishes, per-thread, the saved application SP/IP while it is
// emulating; we weak-reference the accessors so this is a no-op when liballocs is
// absent (symbols resolve to NULL). A thread with a non-NULL saved SP is parked
// in a syscall -> at a GC-safe point -> we scan its roots conservatively from the
// saved context instead of unwinding.
extern "C" void *__systrap_current_saved_sp(void) __attribute__((weak));
extern "C" void *__systrap_current_saved_ip(void) __attribute__((weak));

// Diagnostic A/B gate (read once at init). With STACKSCAN_DIAG_SKIP_UNWIND set,
// an in-systrap thread skips even the conservative root scan (still joins the
// barrier) -- to confirm the root collection is not itself a crash source.
static int diag_skip_unwind = 0;
__attribute__((constructor)) static void alaska_barrier_diag_init(void) {
  diag_skip_unwind = (getenv("STACKSCAN_DIAG_SKIP_UNWIND") != nullptr);
}

// Returns the saved application stack pointer iff this thread is currently parked
// inside a systrap syscall emulation, else NULL (also NULL when liballocs absent,
// since the accessor is a weak undefined symbol then).
static inline void *thread_in_systrap_sp(void) {
  if (&__systrap_current_saved_sp == nullptr) return nullptr; // liballocs absent
  return __systrap_current_saved_sp();
}


enum class StackState {
  ManagedTracked,    // The thread is in managed code, at a poll. (safe to join barrier)
  ManagedUntracked,  // The thread is in managed code, but not at a poll
  Unmanaged,         // The thread is in unmanaged code. (save to join barrier)
};


struct PinSetInfo {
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
#include <alaska/thread_tracking.in.hpp>




static pthread_mutex_t barrier_lock = PTHREAD_MUTEX_INITIALIZER;

// --- Robust stop-the-world rendezvous --------------------------------------
// Replaces a fragile pthread_barrier_t that was destroyed/re-init'd inside
// begin() while threads could still be blocked on it (a guaranteed deadlock at
// thread-count changes), and that required *exactly* num_threads participants --
// so any single thread that could not answer the barrier promptly (e.g. one with
// SIGUSR2 masked inside a runtime lock, or stuck at JOIN_REASON_ABORT)
// permanently wedged the rendezvous.
//
// The orchestrator (barrier_thread_func) signals each mutator with SIGUSR2; each
// runs the signal handler, pins its stack roots, then *parks* here until the
// orchestrator finishes its callback and releases the world. The orchestrator
// waits only for the threads that actually arrived (rv_parked), counted from
// their join_status -- never for a fixed num_threads -- and these objects are
// never destroyed, so a slow or never-arriving thread cannot deadlock it.
static pthread_mutex_t rv_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  rv_cv  = PTHREAD_COND_INITIALIZER;
static int             rv_parked   = 0;     // # participants currently parked (arrived, not released)
static bool            rv_released = true;   // true between barriers: a late/stale arrival must NOT park
static unsigned long   rv_epoch    = 0;      // bumped as each barrier opens: names it (see "Threads that never registered")
static unsigned long   g_open_epoch = 0;     // the orchestrator's: the epoch of its barrier

// Orchestrator: open the rendezvous for a new stop-the-world (call before any
// thread can be signalled). After this, arriving participants park.
static void rv_begin(void) {
  pthread_mutex_lock(&rv_mtx);
  rv_released = false;
  __atomic_store_n(&rv_epoch, rv_epoch + 1, __ATOMIC_SEQ_CST);
  pthread_mutex_unlock(&rv_mtx);
}

// Participant: the epoch of the barrier open now (or of the last one).
static unsigned long rv_epoch_now(void) { return __atomic_load_n(&rv_epoch, __ATOMIC_SEQ_CST); }

// Participant: park until the orchestrator releases the world, then depart. Run
// from the barrier signal handler; safe because the handler is non-reentrant
// (SIGUSR2/SIGILL are masked in it) and the orchestrator -- which also takes
// rv_mtx -- is never itself signalled.
//
// If the barrier is already releasing (rv_released) we must NOT park: this is a
// late arrival (a safepoint poll taken after the orchestrator finished counting)
// or a stale re-delivered signal. Parking now would wait for a release that has
// already happened -- the lost-wakeup deadlock. Returning is safe: the world is
// resuming anyway, and our roots were pinned/unpinned around this call.
//
// With an `epoch` (a thread that joined through a slot of that barrier, see
// untracked_join): returns false, without parking, if another barrier has opened
// since. It must join that one, through that one's slot.
static bool rv_park(unsigned long epoch = 0) {
  pthread_mutex_lock(&rv_mtx);
  if (rv_released) { pthread_mutex_unlock(&rv_mtx); return true; }
  if (epoch && rv_epoch != epoch) { pthread_mutex_unlock(&rv_mtx); return false; }
  rv_parked++;
  pthread_cond_broadcast(&rv_cv);  // notify orchestrator of arrival
  while (!rv_released) pthread_cond_wait(&rv_cv, &rv_mtx);
  rv_parked--;
  pthread_cond_broadcast(&rv_cv);  // notify orchestrator of departure
  pthread_mutex_unlock(&rv_mtx);
  return true;
}

// Orchestrator: block until at least `expected` participants have parked. Called
// after the signal loop has driven every participant into the handler, so the
// count is stable; guarantees all participants have pinned their roots before
// the callback (compaction/reclaim) runs.
static void rv_wait_all_parked(int expected) {
  pthread_mutex_lock(&rv_mtx);
  while (rv_parked < expected) pthread_cond_wait(&rv_cv, &rv_mtx);
  pthread_mutex_unlock(&rv_mtx);
}

// Orchestrator: release every parked participant and wait for them all to leave,
// so no participant is still touching pinned state when the world resumes.
static void rv_release_all(void) {
  pthread_mutex_lock(&rv_mtx);
  rv_released = true;
  pthread_cond_broadcast(&rv_cv);
  while (rv_parked > 0) pthread_cond_wait(&rv_cv, &rv_mtx);
  pthread_mutex_unlock(&rv_mtx);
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



static void record_handle(void* possible_handle, bool marked) {
  // Fast reject via the alignment invariant: only a sign-bit-set word whose >>29 is 8-aligned can
  // name a real mapping slot. Skips Runtime::get() + the handle-table load for ~15/16 of words.
  if (not alaska::Mapping::could_be_aligned_handle(possible_handle)) return;
  alaska::Mapping* m = alaska::Mapping::from_handle(possible_handle);

  // is_live_handle (not just valid_handle + !is_free): a stack word can decode to a slot currently
  // on the allocator's free list, whose word is a raw next-link with the invl bit clear --
  // is_free() would pass it and a pin (hold's fallback) would CAS bit 61 into that link, corrupting the
  // free list. See HandleTable::is_live_handle. (Alignment above is necessary, not sufficient.)
  auto& ht = alaska::Runtime::get().handle_table;
  if (not ht.is_live_handle(m)) return;
  ht.hold(m, marked);  // not the pin bit: that is the program's (alaska_pin)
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

void alaska::barrier::get_pinned_handles(ck::set<void*>& out) {
  unw_cursor_t cursor;
  unw_context_t uc;
  unw_word_t pc, sp, reg;

  unw_getcontext(&uc);
  unw_init_local(&cursor, &uc);
  while (1) {
    int res = unw_step(&cursor);
    if (res == 0) {
      break;
    }
    if (res < 0) {
      printf("unknown libunwind error! %d\n", res);
      abort();
    }
    unw_get_reg(&cursor, UNW_REG_IP, &pc);
    unw_get_reg(&cursor, UNW_REG_SP, &sp);
    // printf("pc:%016lx sp:%016lx ", pc, sp);
    auto it = pin_map.find(pc);
    if (it != pin_map.end()) {
      auto& psi = it->value;
      if (psi.count == 0) continue;  // should not happen!
      unw_get_reg(&cursor, psi.regNum, &reg);


      void** localSet = (void**)(reg + psi.offset);

      for (uint32_t i = 0; i < psi.count; i++) {
        if (might_be_handle(localSet[i])) {
          out.add(localSet[i]);
        }
      }
    }
  }
}



// Conservatively pin (marked=true) or unpin (marked=false) every handle found on
// the stack range [sp_lo, sp_hi) of a thread parked inside a systrap syscall
// emulation. This must be MALLOC-FREE: such a thread may be parked in an
// mmap/brk syscall *issued by malloc*, holding the allocator lock, so building a
// ck::set here (which allocates) would deadlock or corrupt. record_handle only
// does a bounds-checked table lookup + a bit set/clear (no locks, no allocation),
// and ignores non-handles, so we call it directly. Over-approximation is GC-safe
// (never under-pins). We re-scan to unpin rather than remembering a set.
static void mark_conservative_range(void* sp_lo, void* sp_hi, bool marked) {
  if (!sp_lo || !sp_hi || sp_lo >= sp_hi) return;
  for (void** p = (void**) sp_lo; p < (void**) sp_hi; ++p) {
    record_handle(*p, marked);
  }
}


// --- Stackscan "present" scan during the barrier ------------------------------
// The stackscan collector reclaims zero-refcount handles that are not on any
// thread's stack. It reuses THIS barrier: while the world is stopped, each
// participating thread conservatively scans its own [sp, stack_top) + saved
// registers and marks every handle-looking word into the present bitmap (a safe
// superset of its true stack roots -- never frees a live handle, and independent
// of the precise `pinned` bit the cycle collector uses). The reclaim pass then
// runs in the barrier callback (alaska::reclaim_dead_handles). The scan runs
// inside the existing barrier signal handler -- no extra signal, no extra
// rendezvous (rv_park is the rendezvous). g_present_scan is set by
// barrier_thread_func only on reclaim cycles so non-reclaim barriers pay nothing.
// The present-bitmap stackscan exists only to support refcount reclamation
// (alaska::gc::present_* live in gc_bitmaps.cpp, which is compiled only when
// ALASKA_ENABLE_REFCOUNT is on). Anchorage-only / noservice builds have no
// reclaim pass, so the whole present-scan subsystem is compiled out -- otherwise
// libalaska would carry an undefined reference to alaska::gc::present_mark.
#if ALASKA_ENABLE_REFCOUNT
static volatile int g_present_scan = 0;

// Mark one candidate word present iff it is a live (allocated, non-free) handle.
// Mirrors record_handle's checks but targets the present bitmap. Async-signal-safe
// (is_live_handle does only lock-free loads + pointer arithmetic, no allocation).
static inline void scan_mark_present(void* possible_handle) {
  if (not alaska::Mapping::could_be_aligned_handle(possible_handle)) return;  // cheap early-out
  alaska::Mapping* m = alaska::Mapping::from_handle(possible_handle);
  if (not alaska::Runtime::get().handle_table.is_live_handle(m)) return;
  alaska::gc::present_mark(m);
}

static void scan_conservative_present(void* lo, void* hi) {
  if (!lo || !hi || lo >= hi) return;
  for (void** p = (void**)lo; p < (void**)hi; ++p) {
    scan_mark_present(*p);
  }
}

static void scan_registers_present(ucontext_t* uc) {
#if defined(__amd64__)
  for (int i = 0; i < NGREG; i++) {
    scan_mark_present((void*)uc->uc_mcontext.gregs[i]);
  }
#endif
}
#endif  // ALASKA_ENABLE_REFCOUNT

// Conservatively pin/unpin every handle-looking value held in the interrupted
// thread's registers (companion to mark_conservative_range for the stack). Used
// by the barrier handler's normal path instead of libunwind-based precise
// pinning, which is not signal-reentrant.
static void mark_registers_conservative(ucontext_t* uc, bool marked) {
#if defined(__amd64__)
  for (int i = 0; i < NGREG; i++) {
    record_handle((void*)uc->uc_mcontext.gregs[i], marked);
  }
#endif
}

// Called from the barrier signal handler on each participating thread when a
// reclaim cycle is active: conservatively mark this thread's stack+register
// handles present. `sp_lo` is the thread's stack pointer at the interrupt
// (systrap saved SP, or ucontext RSP); registers are only scanned when not parked
// in systrap (then the live registers are the app's, not the handler's).
#if ALASKA_ENABLE_REFCOUNT
static inline void present_scan_self(void* sp_lo, ucontext_t* uc, bool from_systrap) {
  if (!g_present_scan) return;
  void* sp_hi = alaska::thread_tracking::my_state.stack_top;
  scan_conservative_present(sp_lo, sp_hi);
  if (!from_systrap) scan_registers_present(uc);
}

extern "C" void alaska_gc_present_scan_set(int on) {
  __atomic_store_n(&g_present_scan, on, __ATOMIC_RELEASE);
}

// The main executable's initialized data + BSS hold handle-typed C globals, which are GC roots
// exactly like the stack and registers -- but nothing else scans them. A handle reachable ONLY
// through a global (or a refcount-0 handle parked there, e.g. a long-lived root in a static) is
// otherwise invisible to the present-set and reclaim_dead_handles frees it. Conservatively mark
// every handle-looking word in [__data_start, _end) present, ONCE per barrier (globals are
// shared, so the orchestrator does this rather than every participant -- unlike the per-thread
// stack/register scan above). Linker-provided bounds for the main image; this does NOT cover
// shared-library data segments (libalaska/libc globals are runtime-internal, not app roots).
// Conservative, so any false positive only over-retains. Pinning is NOT needed here: handles are
// stable across compaction, so a global's handle value stays valid even if its object moves.
// Weak so an image without these standard linker symbols still loads (they then resolve to 0 and
// the scan is skipped). If they resolve to libalaska's own data rather than the executable's it is
// still safe -- a conservative over-scan only over-retains; for a precise multi-image scan switch
// to dl_iterate_phdr over each object's writable PT_LOAD.
extern "C" char __data_start[] __attribute__((weak));
extern "C" char _end[] __attribute__((weak));
extern "C" void alaska_gc_scan_globals_present(void) {
  if (!g_present_scan) return;
  void *lo = (void *)__data_start, *hi = (void *)_end;
  if (lo == nullptr || hi == nullptr || lo >= hi) return;  // symbols absent/unresolved
  scan_conservative_present(lo, hi);
}
#else
// No reclaim pass without reference counting: the barrier handler still calls
// present_scan_self on every participating thread, so keep it as a no-op.
static inline void present_scan_self(void*, ucontext_t*, bool) {}
#endif  // ALASKA_ENABLE_REFCOUNT


// Why a stack cannot be scanned. Each is said once, by its address.
static const char kNoOwnStack[] = "it never registered, and its stack cannot be read";
static const char kNoMapping[] = "its stack pointer is in no mapping of /proc/self/maps";
static const char kTooBig[] = "its stack is over 256 MiB";
static const char kUnreadable[] = "part of its stack could not be read";

// The barrier fails: a thread's stack cannot be scanned. Says so once per cause.
// write(2), not stdio: the world is stopped, and a stopped thread may hold its locks.
static void untracked_cannot_scan(long tid, const char* why) {
  static const char* said[8];
  for (int i = 0; i < 8; i++) {
    const char* cur = nullptr;
    if (__atomic_compare_exchange_n(&said[i], &cur, why, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
      break;
    if (cur == why) return;
  }
  char msg[300];
  int n = snprintf(msg, sizeof(msg),
      "alaska: thread %ld has no known stack top (%s), so its stack cannot be scanned: the GC "
      "and compaction do nothing while it runs\n",
      tid, why);
  if (n > 0) (void)!write(STDERR_FILENO, msg, n);
}

static bool scan_own_untracked(void* sp_lo, bool marked);

// Is `sp` on the stack the calling thread registered with? Not on a stack it made
// itself (a coroutine's, from makecontext; a sigaltstack): scanning from there up to
// the registered top runs through unmapped memory (sp below) or scans nothing (sp
// above), and its own stack, which still holds its caller's roots, is not found.
// True when the stack's extent is not on record (scanned as before).
static bool on_registered_stack(void* sp) {
  void* lo = alaska::thread_tracking::my_state.stack_bottom;
  void* hi = alaska::thread_tracking::my_state.stack_top;
  return !lo || !hi || (sp >= lo && sp < hi);
}

// A barrier fails when a thread in it is on a stack of its own making: its
// handler stores the barrier's epoch here. Said once. write(2), not stdio.
static unsigned long g_own_stack_epoch = 0;
static void say_own_stack(long tid) {
  static int said = 0;
  if (__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) return;
  char msg[300];
  int n = snprintf(msg, sizeof(msg),
      "alaska: thread %ld stopped on a stack of its own making (a coroutine's, a sigaltstack), "
      "so its own stack cannot be scanned: the GC and compaction are paused while a thread is "
      "on one, and go on once it is back on its own stack\n",
      tid);
  if (n > 0) (void)!write(STDERR_FILENO, msg, n);
}

// Pin (marked) or unpin the calling thread's own roots: what the orchestrator does
// for itself at either end of a barrier, the participants having done the same
// for themselves in the signal handler. And done the same way, by a conservative
// scan of the thread's stack, for the reason given there and one more.
//
// This used to be get_pinned_handles(), the precise walk with libunwind. But the
// world is stopped while it runs, and each parked thread was stopped wherever it
// happened to be, holding whatever locks it happened to hold; the orchestrator
// can wait for none of them. libunwind takes the dynamic loader's lock
// (dl_iterate_phdr) and maps memory, and under liballocs that mmap is trapped,
// handled under liballocs' own locks and traced to stderr. A thread parked inside
// dlclose, inside liballocs, or halfway through an fprintf(stderr) then holds what
// the orchestrator is waiting for, and waits itself to be released by it: the
// process hangs, both threads asleep.
//
// A thread that never registered (with_barrier from a thread libc made) has no
// stack top on record: its stack is scanned as an untracked thread's (below).
// False if it cannot be: the barrier fails.
__attribute__((noinline)) static bool mark_own_roots(bool marked) {
  void* sp_hi = alaska::thread_tracking::my_state.stack_top;
  // Callee-saved registers may hold a caller's handles: have them all spilled
  // into this frame, then scan from the bottom of it. The frames between here
  // and the caller of begin()/end() differ from one call to the other, but a
  // handle that is live across the barrier is in a frame above them or in a
  // callee-saved register, and so is found both times.
  __builtin_unwind_init();
  void* sp_lo = __builtin_alloca(2 * sizeof(void*));
  if (!on_registered_stack(sp_lo)) {
    if (marked) say_own_stack(syscall(SYS_gettid));
    return false;
  }
  if (sp_hi) {
    mark_conservative_range(sp_lo, sp_hi, marked);
    return true;
  }
  if (alaska::thread_tracking::my_state.tid != 0) return true;
  if (scan_own_untracked(sp_lo, marked)) return true;
  if (marked) untracked_cannot_scan(syscall(SYS_gettid), kNoOwnStack);
  return false;
}


// --- Threads that never registered -------------------------------------------
// A thread joins the registry above only through the pthread_create wrapper (or
// alaska_init). One made before libalaska was loaded (it can come by dlopen), one
// whose pthread_create bound to libc's (Python's, when Python dlopens the
// runtime), one made by clone: no barrier signalled or scanned it, so the GC freed
// what only it held and compaction moved what it was using. (One that ran managed
// code did trap at a patched safepoint, but with no stack top on record its stack
// went unscanned.) Each barrier now takes part with every thread of the process:
//  - the orchestrator lists /proc/self/task and gives each thread that is neither
//    registered nor itself a slot here (only it writes the table, under
//    barrier_lock), and signals it with tgkill;
//  - the handler, on such a thread, finds its slot by its tid and the barrier's
//    epoch (loads only: no lock, no allocation, no TLS but initial-exec) and
//    publishes where it stopped there: its stack pointer, its registers, its thread
//    pointer. Then it parks as any participant does;
//  - once every listed thread has stopped, the orchestrator lists again: a thread
//    one of them made before it stopped is listed now, and is stopped in turn;
//  - with the world stopped, the orchestrator scans each one's stack, from below
//    its red zone to its top (stack_top_of), through process_vm_readv, which stops
//    short instead of faulting if the memory has changed since: it pins what it
//    finds, and marks it present for the GC; end() unpins the same.
// A thread that cannot be stopped (it blocks SIGUSR2) or a stack that cannot be
// scanned fails the barrier, as a registered thread that does not answer always
// has: with_barrier then runs nothing, and the thread or the cause is named once.
// A slot is let go once its thread has left the process (tgkill finds no such
// task); a tid that comes back is a new thread's.
// What it costs the program: every thread of the process, not only alaska's, takes
// SIGUSR2 at every barrier -- a library that uses SIGUSR2 itself has its handler
// replaced (as before), and an interrupted call that is not restarted returns
// early more often. A helper thread that blocks every signal (a timer's, an AIO
// one) pauses the GC and compaction for as long as it lives. The handler reads the
// thread's TLS (initial-exec): a thread clone made without CLONE_SETTLS uses its
// maker's, which is mapped; one made with a TLS that is not set up faults there.
static constexpr int kMaxUntracked = 4096;
static constexpr int kMaxTasks = 16384;
#if defined(__amd64__)
static constexpr int kRegs = NGREG;
#else
static constexpr int kRegs = 1;
#endif
static constexpr long kStackRedZone = 128;  // see the handler
// A stack larger than this is no thread's stack: a thread run on a block of a large
// heap mapping (an arena, the heap's own reservation) would have it all scanned.
// It is not scanned, and the barrier fails, saying why.
static constexpr uintptr_t kMaxStackScan = 256UL << 20;

struct Untracked {
  long tid;              // 0: free
  unsigned long epoch;   // the barrier that listed it last
  bool gone;             // has left the process (ESRCH) during this barrier: its tid is free
  // A zombie this barrier: not waited for. Only the main thread stays one (after
  // pthread_exit, till the process ends) and keeps the mark; another thread is a
  // zombie only while a tracer has not reaped it, and is looked at again.
  bool zombie;
  AlaskaThreadState st;  // tid, said_no_stop, join_status, arrived_epoch...
  // The handler's, before it joins: where the application's stack stopped (systrap's
  // saved one, if in a trapped system call), where its scan starts, the thread
  // pointer and the registers (none in a trapped system call).
  uintptr_t sp, from, self;
  uintptr_t regs[kRegs];
  // The orchestrator's: the mapping that held sp, and the end of the one that held
  // the thread pointer (0: none), for thread pointer `at`.
  uintptr_t lo, hi, tp_hi, at;
  // What it pinned, for end() to unpin: [scan_lo, scan_hi) in barrier scan_epoch.
  uintptr_t scan_lo, scan_hi;
  unsigned long scan_epoch;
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
// of the same kind, and splits it where part of it is mprotect'ed or mlock'ed.
// Else (the main thread, whose thread pointer is not on its stack; a thread clone
// made without CLONE_SETTLS, whose thread pointer is its maker's) the stack
// pointer's mapping's end.
static uintptr_t stack_top_of(uintptr_t sp, uintptr_t tp, uintptr_t hi, uintptr_t tp_hi,
                              bool own) {
  if (!own || tp_hi == 0 || tp <= sp || tp - sp > kMaxStackScan) return hi;
  uintptr_t delta = __atomic_load_n(&g_tcb_delta, __ATOMIC_RELAXED);
  uintptr_t top = (tp + (delta ? delta : 1) + 4095) & ~(uintptr_t)4095;
  return top < tp_hi ? top : tp_hi;
}

// Does another thread than `self` (a registered one, a slot of barrier `e`, the
// orchestrator) have thread pointer `tp`? Then it is not that of `self`'s own.
static bool tp_shared(uintptr_t tp, const AlaskaThreadState* self, unsigned long e) {
  bool shared = self != &alaska::thread_tracking::my_state && tp == (uintptr_t)pthread_self();
  alaska::thread_tracking::threads().for_each_locked([&](auto, AlaskaThreadState* s) {
    if (s != self && s->tp == tp) shared = true;
  });
  for (int i = 0; i < g_untracked_hi && !shared; i++) {
    Untracked* u = &g_untracked[i];
    if (u->tid == 0 || u->epoch != e || u->gone || &u->st == self) continue;
    if (u->st.join_status != ALASKA_JOIN_REASON_NOT_JOINED && u->self == tp) shared = true;
  }
  return shared;
}

extern "C" size_t alaska_barrier_untracked_slots(void) {
  return __atomic_load_n(&g_untracked_hi, __ATOMIC_ACQUIRE);
}

// The handler's: the slot barrier `e` gave thread `tid`, or null.
static Untracked* untracked_find(long tid, unsigned long e) {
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

static bool in_sorted(const long* a, int n, long tid) {
  int lo = 0, hi = n;
  while (lo < hi) {
    int mid = (lo + hi) / 2;
    if (a[mid] < tid)
      lo = mid + 1;
    else
      hi = mid;
  }
  return lo < n && a[lo] == tid;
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

// Is the task a zombie (or dead)? A zombie is listed, and takes signals, but runs
// no handler: the main thread after pthread_exit, till the process ends; another
// thread only while a tracer (gdb, strace) has not reaped it.
static bool task_is_zombie(long tid) {
  char buf[512];
  if (!task_proc_line(tid, "stat", "", buf, sizeof(buf))) return false;
  const char* paren = strrchr(buf, ')');  // the name may hold one
  if (!paren || paren[1] != ' ') return false;
  return paren[2] == 'Z' || paren[2] == 'X' || paren[2] == 'x';
}

// Barrier `e` lists thread `u` (it must stop).
static void untracked_enlist(Untracked* u, unsigned long e) {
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

static Untracked* untracked_claim(long tid, unsigned long e) {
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
static int untracked_discover(unsigned long e, bool first) {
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
  if (!in_sorted(g_tasks, n, me)) return -3;
  // The first listing lets go of the slots of threads that have left first, so
  // that a table full of them does not fail the barrier.
  for (int j = 0; first && j < g_untracked_hi; j++) {
    Untracked* u = &g_untracked[j];
    if (u->tid == 0 || in_sorted(g_tasks, n, u->tid)) continue;
    if (syscall(SYS_tgkill, getpid(), u->tid, 0) != 0 && errno == ESRCH)
      __atomic_store_n(&u->tid, 0, __ATOMIC_RELEASE);
  }
  int added = 0;
  for (int i = 0; i < n; i++) {
    long tid = g_tasks[i];
    if (tid == me || in_sorted(g_registered, g_nregistered, tid)) continue;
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
    if (u->tid == 0 || u->epoch == e || u->tid == me ||
        in_sorted(g_registered, g_nregistered, u->tid))
      continue;
    untracked_enlist(u, e);
    added++;
  }
  return added;
}

// Signal each thread of barrier `e` that has not joined. One that has left the
// process is not waited for, nor a zombie. Returns whether any is still to join;
// `abort` if one asked the barrier to.
static bool untracked_signal(unsigned long e, int retries, bool& abort) {
  bool waiting = false;
  pid_t pid = getpid();
  for (int i = 0; i < g_untracked_hi; i++) {
    Untracked* u = &g_untracked[i];
    if (u->tid == 0 || u->epoch != e || u->gone || u->zombie) continue;
    int status = __atomic_load_n(&u->st.join_status, __ATOMIC_ACQUIRE);
    if (status != ALASKA_JOIN_REASON_NOT_JOINED) {
      if (status == ALASKA_JOIN_REASON_ABORT) abort = true;
      continue;
    }
    if (retries == 3 && task_is_zombie(u->tid)) {
      u->zombie = true;
      continue;
    }
    if (syscall(SYS_tgkill, pid, u->tid, SIGUSR2) != 0 && errno == ESRCH) {
      u->gone = true;
      continue;
    }
    waiting = true;
  }
  return waiting;
}

// How many threads joined barrier `e` through a slot (they park, and are waited for).
static int untracked_joined(unsigned long e) {
  int joined = 0;
  for (int i = 0; i < g_untracked_hi; i++) {
    Untracked* u = &g_untracked[i];
    if (u->tid == 0 || u->epoch != e || u->gone || u->zombie) continue;
    if (__atomic_load_n(&u->st.join_status, __ATOMIC_ACQUIRE) != ALASKA_JOIN_REASON_NOT_JOINED)
      joined++;
  }
  return joined;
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

// Is [lo, hi) readable memory, by /proc/self/maps? (For a scan without
// process_vm_readv, which would fault where it is not.)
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

// One word of a thread that never registered, as the handler does a registered
// thread's: pin (or unpin) the handle it may be, mark it present for the GC.
static void untracked_word(void* w, bool marked) {
  record_handle(w, marked);
  if (!marked) return;
#if ALASKA_ENABLE_REFCOUNT
  if (g_present_scan) scan_mark_present(w);
#endif
}

// Scan [lo, hi) of a stack through process_vm_readv, a page per iovec: where the
// memory is not mapped as it was when the bounds were found, the read stops short
// (at the end of the readable memory above lo) instead of faulting. False then:
// the rest of the stack was not scanned.
static bool scan_foreign(uintptr_t lo, uintptr_t hi, bool marked) {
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
    for (size_t i = 0; i < (size_t)got / sizeof(void*); i++) untracked_word(buf[i], marked);
    if ((size_t)got < local.iov_len) return false;
    lo += got;
  }
  return true;
}

static bool scan_stack(uintptr_t lo, uintptr_t hi, bool marked) {
  if (vm_readv_ok()) return scan_foreign(lo, hi, marked);
  if (!readable(lo, hi)) return false;
  for (void** p = (void**)lo; p < (void**)hi; p++) untracked_word(*p, marked);
  return true;
}

// With the world stopped: pin and mark present what the stack and registers
// of each thread barrier `e` stopped through a slot hold. False if a stack could
// not be scanned (each such thread is named once per cause): the barrier fails.
static bool untracked_scan(unsigned long e) {
  bool vm = vm_readv_ok(), resolve = false, all = true;
  for (int i = 0; i < g_untracked_hi; i++) {
    Untracked* u = &g_untracked[i];
    if (u->tid == 0 || u->epoch != e || u->gone || u->zombie) continue;
    if (u->st.join_status == ALASKA_JOIN_REASON_NOT_JOINED) continue;
    if (!vm || u->at != u->self || u->sp < u->lo || u->sp >= u->hi) {
      u->lo = u->hi = u->tp_hi = u->at = 0;  // at 0: to be found
      resolve = true;
    }
  }
  if (resolve) {
    for_each_mapping([&](uintptr_t lo, uintptr_t hi) {
      for (int i = 0; i < g_untracked_hi; i++) {
        Untracked* u = &g_untracked[i];
        if (u->tid == 0 || u->epoch != e || u->gone || u->zombie || u->at != 0) continue;
        if (u->st.join_status == ALASKA_JOIN_REASON_NOT_JOINED) continue;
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
    if (u->tid == 0 || u->epoch != e || u->gone || u->zombie) continue;
    if (u->st.join_status == ALASKA_JOIN_REASON_NOT_JOINED) continue;
    const char* why = nullptr;
    uintptr_t top =
        u->hi ? stack_top_of(u->sp, u->self, u->hi, u->tp_hi, !tp_shared(u->self, &u->st, e)) : 0;
    if (top == 0)
      why = kNoMapping;
    else if (top - u->sp > kMaxStackScan)
      why = kTooBig;
    if (why) {
      untracked_cannot_scan(u->tid, why);
      all = false;
      continue;
    }
    uintptr_t lo = u->from < u->lo ? u->lo : u->from;
    for (int r = 0; r < kRegs; r++) untracked_word((void*)u->regs[r], true);
    u->scan_lo = lo;
    u->scan_hi = top;
    u->scan_epoch = e;
    if (!scan_stack(lo, top, true)) {
      // Part of it cannot be read (unmapped or mprotect'ed since its mapping was
      // found): the rest was not scanned. Next time, find its mapping again.
      u->lo = u->hi = u->tp_hi = 0;
      untracked_cannot_scan(u->tid, kUnreadable);
      all = false;
    }
  }
  return all;
}

// end(): unpin what untracked_scan pinned in barrier `e`, the world still stopped.
static void untracked_unpin(unsigned long e) {
  for (int i = 0; i < g_untracked_hi; i++) {
    Untracked* u = &g_untracked[i];
    if (u->tid == 0 || u->scan_epoch != e) continue;
    for (int r = 0; r < kRegs; r++) untracked_word((void*)u->regs[r], false);
    scan_stack(u->scan_lo, u->scan_hi, false);
    u->scan_epoch = 0;
  }
}

// The orchestrator's own stack, when it never registered (with_barrier from a
// thread libc made): from `sp_lo` to its top. The world is not stopped: only
// through process_vm_readv. False if that cannot be.
static bool scan_own_untracked(void* sp_lo, bool marked) {
  uintptr_t sp = (uintptr_t)sp_lo, tp = (uintptr_t)pthread_self(), hi = 0, tp_hi = 0;
  if (!vm_readv_ok()) return false;
  for_each_mapping([&](uintptr_t lo, uintptr_t end) {
    if (sp >= lo && sp < end) hi = end;
    if (tp >= lo && tp < end) tp_hi = end;
  });
  bool own = !tp_shared(tp, &alaska::thread_tracking::my_state, 0);
  uintptr_t top = hi ? stack_top_of(sp, tp, hi, tp_hi, own) : 0;
  if (top == 0 || top - sp > kMaxStackScan) return false;
  return scan_foreign(sp, top, marked);
}

// The threads cannot be listed: those not made through alaska's pthread_create
// are not stopped, so the barrier fails. Says so once per cause.
static void untracked_cannot(int why) {
  static int said[3];  // once per cause
  if (__atomic_exchange_n(&said[-why - 1], 1, __ATOMIC_RELAXED)) return;
  char msg[300];
  int n = why == -1
              ? snprintf(msg, sizeof(msg),
                    "alaska: /proc/self/task cannot be read, so threads not made through "
                    "alaska's pthread_create cannot be stopped by a barrier: the GC and "
                    "compaction do nothing (mount /proc)\n")
          : why == -3
              ? snprintf(msg, sizeof(msg),
                    "alaska: /proc does not describe this process's threads (another pid "
                    "namespace?), so threads not made through alaska's pthread_create cannot "
                    "be stopped by a barrier: the GC and compaction do nothing (mount a /proc "
                    "of this pid namespace)\n")
              : snprintf(msg, sizeof(msg),
                    "alaska: too many threads for a barrier (over %d not made through "
                    "alaska's pthread_create, or over %d in all): the GC and compaction do "
                    "nothing (raise kMaxUntracked or kMaxTasks in rt/barrier.cpp)\n",
                    kMaxUntracked, kMaxTasks);
  if (n > 0) (void)!write(STDERR_FILENO, msg, n);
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
static void say_not_stopped(AlaskaThreadState* state, unsigned long e, bool blocked_only) {
  if (state->join_status != ALASKA_JOIN_REASON_NOT_JOINED) return;
  if (state->said_no_stop) return;
  if (blocked_only && (state->blocked_epoch != e || state->blocked_looks < 2)) return;
  state->said_no_stop = true;
  char comm[32] = "?", *nl;
  if (task_proc_line(state->tid, "comm", "", comm, sizeof(comm)) && (nl = strchr(comm, '\n')))
    *nl = '\0';
  char msg[400];
  int n = snprintf(msg, sizeof(msg),
      "alaska: barrier abandoned: thread %ld (%s) did not stop: %s (a library's helper thread: "
      "timers, AIO; or pthread_sigmask in the program). Unblock SIGUSR2 in it: the GC and "
      "compaction skip every round while it does not answer.\n",
      state->tid, comm,
      blocked_only ? "it blocks SIGUSR2"
                   : "not after 1000 SIGUSR2 signals (about a second), usually as it blocks them");
  if (n > 0) (void)!write(STDERR_FILENO, msg, n);
}

static void say_not_stopped(unsigned long e, bool blocked_only) {
  alaska::thread_tracking::threads().for_each_locked([&](auto thread, AlaskaThreadState* state) {
    if (state != &alaska::thread_tracking::my_state) say_not_stopped(state, e, blocked_only);
  });
  for (int i = 0; i < g_untracked_hi; i++) {
    Untracked* u = &g_untracked[i];
    if (u->tid != 0 && u->epoch == e && !u->gone && !u->zombie)
      say_not_stopped(&u->st, e, blocked_only);
  }
}

// A look, in barrier `e`, at a thread that has not come: does it block the signal?
// Two looks in a row that say so: it would not come within the second either.
// A thread in the handler also shows SIGUSR2 blocked (the handler masks it): one
// that has arrived is not looked at. Returns whether it has blocked at two looks.
static bool look_blocks_usr2(AlaskaThreadState* state, unsigned long e) {
  if (state->join_status != ALASKA_JOIN_REASON_NOT_JOINED) return false;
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
static bool one_blocks_usr2(unsigned long e) {
  bool found = false;
  alaska::thread_tracking::threads().for_each_locked([&](auto thread, AlaskaThreadState* state) {
    if (state == &alaska::thread_tracking::my_state || state->tid == 0) return;
    if (look_blocks_usr2(state, e)) found = true;
  });
  for (int i = 0; i < g_untracked_hi; i++) {
    Untracked* u = &g_untracked[i];
    if (u->tid == 0 || u->epoch != e || u->gone || u->zombie) continue;
    if (u->st.join_status != ALASKA_JOIN_REASON_NOT_JOINED) continue;
    if (task_is_zombie(u->tid))
      u->zombie = true;
    else if (look_blocks_usr2(&u->st, e))
      found = true;
  }
  return found;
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



// A barrier that fails says why on stderr (the program's stdout is its own), once per cause
// for the process: a failed barrier is retried every few hundred ms. write(2), not stdio: a
// thread that joined may have stopped inside stdio holding its lock.
static void say_once(bool* said, const char* msg) {
  if (__atomic_exchange_n(said, true, __ATOMIC_ACQ_REL)) return;
  (void)!write(STDERR_FILENO, msg, strlen(msg));
}

// A participant asked the barrier to abort.
static void say_abort(void) {
  static bool said_abort;
  say_once(&said_abort,
      "alaska: barrier abandoned: a thread was stopped in compiled code away from a poll, "
      "where it cannot join (usually a very long stretch with no loop iteration or call); "
      "the GC and compaction skip the round. Split that stretch with a call.\n");
}

bool alaska::barrier::begin(void) {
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

  // Every thread of the process takes part, registered or not (see "Threads that
  // never registered"): list the others before anyone can be signalled. (rv_begin
  // bumps the epoch to this one.)
  unsigned long epoch = rv_epoch + 1;
  g_open_epoch = epoch;
  int listed = untracked_discover(epoch, true);
  if (listed < 0) untracked_cannot(listed);

  // Open the rendezvous before anyone can be signalled, so arriving participants
  // park rather than skip.
  rv_begin();

  // now, patch the threads!
  patchSignal();
  int retries = 0;
  int signals_sent = 0;

  // A thread that cannot be stopped fails the barrier: with_barrier then runs
  // nothing, as nothing may run with a thread still going.
  bool success = listed >= 0;

  // Make sure the threads that are in unmanaged (library) code get signalled.
  while (listed >= 0) {
    bool sent_signal = false;

    alaska::thread_tracking::threads().for_each_locked([&](auto thread, auto* state) {
      if (state->join_status == ALASKA_JOIN_REASON_NOT_JOINED) {
        pthread_kill(thread, SIGUSR2);
        sent_signal = true;
        signals_sent++;
      }

      if (state->join_status == ALASKA_JOIN_REASON_ABORT) {
        success = false;
        say_abort();
      }
    });
    bool abort = false;
    if (untracked_signal(epoch, retries, abort)) sent_signal = true;
    if (abort) {
      success = false;
      say_abort();
    }
    bool relisted = false;
    if (!sent_signal) {
      // Every listed thread has stopped: one it made before it stopped is listed now.
      int more = untracked_discover(epoch, false);
      if (more < 0) {
        untracked_cannot(more);
        success = false;
      }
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
      success = false;
      say_not_stopped(epoch, false);
      break;
    }
    if (!relisted) usleep(1000);  // lazy optimization
  }


  // Count the participants that actually joined (set a join reason other than
  // ORCHESTRATOR). The rendezvous waits for exactly these -- not num_threads --
  // so a thread that never answered (still NOT_JOINED at the retry cap) cannot
  // wedge the barrier; it is simply not part of this stop-the-world.
  int joined = untracked_joined(epoch);
  alaska::thread_tracking::threads().for_each_locked([&](auto thread, auto* state) {
    if (state->join_status != ALASKA_JOIN_REASON_NOT_JOINED &&
        state->join_status != ALASKA_JOIN_REASON_ORCHESTRATOR) {
      joined++;
    }
  });

  // Pin the orchestrator's own roots, then wait until every joined participant
  // has parked (and therefore pinned its roots) before returning to the caller,
  // which runs the stop-the-world callback. Then, with the world stopped, the
  // stacks of the threads that never registered.
  if (!mark_own_roots(/*pin*/ true)) success = false;
  rv_wait_all_parked(joined);
  if (__atomic_load_n(&g_own_stack_epoch, __ATOMIC_SEQ_CST) == epoch) success = false;
  if (success && !untracked_scan(epoch)) success = false;

  (void)signals_sent;
  (void)num_threads;


  return success;
}




void alaska::barrier::fork_prepare(void) {
  pthread_mutex_lock(&barrier_lock);
  alaska::thread_tracking::threads().lock_thread_creation();
}

void alaska::barrier::fork_parent(void) {
  alaska::thread_tracking::threads().unlock_thread_creation();
  pthread_mutex_unlock(&barrier_lock);
}

// The other threads are gone, and their registry entries with them. No barrier is
// open (fork_prepare waited for any to end).
void alaska::barrier::fork_child(void) {
  alaska::thread_tracking::threads().forget_all_but_self_locked();
  alaska::thread_tracking::threads().unlock_thread_creation();
  rv_parked = 0;
  rv_released = true;
  pthread_mutex_unlock(&barrier_lock);
}


void alaska::barrier::end(void) {
  patchNop();

  // Unpin the orchestrator's own roots and the untracked threads' stacks, then
  // release every parked participant and wait for them all to leave before
  // letting the world run again.
  mark_own_roots(/*unpin*/ false);
  untracked_unpin(g_open_epoch);
  rv_release_all();

  // Unlock all the locks we took.
  alaska::thread_tracking::threads().unlock_thread_creation();
  pthread_mutex_unlock(&barrier_lock);
}




void alaska_barrier(void) {
  // alaska::service::barrier();
}


// Initial-exec, as all the handler's TLS: a thread made before libalaska was
// loaded would reach a dynamic one through __tls_get_addr, which may allocate.
static __attribute__((tls_model("initial-exec"))) thread_local bool invalid_state_abort = false;

// Re-entrancy guard for the barrier handler. The handler blocks in futex syscalls
// (rv_park's mutex/cond). Under liballocs/systrap those syscalls are emulated with
// the application signal mask -- which does NOT include our sa_mask -- so a second
// SIGUSR2 can be delivered *while the handler is mid-rv_park*, re-entering the
// handler and self-deadlocking on the (non-recursive) rv_mtx it already holds.
// A nested invocation is always a spurious re-delivery of the same barrier (a
// thread participates in at most one barrier at a time and cannot start a new one
// while parked), so it is safe -- and necessary -- to make it a no-op.
static __attribute__((tls_model("initial-exec"))) thread_local int in_barrier_handler = 0;

static void alaska_barrier_signal_handler_impl(int sig, siginfo_t* info, void* ptr);

// The interrupted code's errno, put back on every return: the handler's system
// calls (the futex waits of rv_park, sigaction) may set it.
struct SavedErrno {
  int saved = errno;
  ~SavedErrno() { errno = saved; }
};

static void alaska_barrier_signal_handler(int sig, siginfo_t* info, void* ptr) {
  SavedErrno saved_errno;
  // In a no-stop region (see NoStop.h): not now. The orchestrator signals
  // again until the thread joins.
  if (sig == SIGUSR2 && alaska_no_stop_depth > 0) return;
  if (in_barrier_handler) return;
  in_barrier_handler = 1;
  alaska_barrier_signal_handler_impl(sig, info, ptr);
  in_barrier_handler = 0;
}

// A thread that never registered joins barrier `epoch` through its slot: it
// publishes where it stopped, for the orchestrator to scan (untracked_scan), and
// parks. If a barrier has opened since it read the epoch, through that one's slot.
// What is scanned is what the handler scans of a registered thread: in a trapped
// system call (`systrap`), from systrap's saved stack pointer, without the
// registers (they are the handler's); else from below the red zone, with them.
static void untracked_join(Untracked* u, long tid, unsigned long epoch, void* app_sp,
                           ucontext_t* uc, bool systrap, int status) {
  while (true) {
    u->sp = (uintptr_t)app_sp;
    u->from = systrap ? u->sp : u->sp - kStackRedZone;
    u->self = (uintptr_t)pthread_self();
    for (int r = 0; r < kRegs; r++) u->regs[r] = systrap ? 0 : uc->uc_mcontext.gregs[r];
    __atomic_store_n(&u->st.join_status, status, __ATOMIC_RELEASE);
    if (rv_park(epoch)) return;
    epoch = rv_epoch_now();
    if (!(u = untracked_find(tid, epoch))) return;
  }
}

// A thread stopped on a stack of its own making scans nothing (on_registered_stack)
// and fails the barrier it parks in, so nothing runs that needs its roots.
static void park_off_stack(long tid, unsigned long epoch) {
  say_own_stack(tid);
  do {
    epoch = rv_epoch_now();
    __atomic_store_n(&g_own_stack_epoch, epoch, __ATOMIC_SEQ_CST);
  } while (!rv_park(epoch));
}

static void alaska_barrier_signal_handler_impl(int sig, siginfo_t* info, void* ptr) {
  ucontext_t* ucontext = (ucontext_t*)ptr;

  // A thread that never registered takes part through the slot this barrier
  // listed it in; a registered one through its own state. Any other (made since
  // the listing) is signalled again once listed.
  unsigned long epoch = rv_epoch_now();
  long tid = syscall(SYS_gettid);
  Untracked* untracked = untracked_find(tid, epoch);
  if (!untracked && alaska::thread_tracking::my_state.tid == 0) return;
  AlaskaThreadState* self = untracked ? &untracked->st : &alaska::thread_tracking::my_state;
  // It takes the signal: whatever its mask shows while it is in here (the handler
  // masks SIGUSR2), it does not block it (one_blocks_usr2).
  __atomic_store_n(&self->arrived_epoch, epoch, __ATOMIC_RELEASE);

  // --- In-systrap fast path -------------------------------------------------
  // If this thread is parked inside a liballocs/systrap syscall emulation it is
  // at a GC-safe point (blocked in a syscall, not mutating the managed heap).
  // We must NOT unwind the live stack here: that would cross the nested systrap
  // and kernel signal frames and corrupt the thread's resume (the source of the
  // flaky SIGSEGV rip=0 / self-SIGPIPE / abort). Instead scan roots
  // conservatively from systrap's saved application context, then join.
  {
    void *saved_sp = thread_in_systrap_sp();
    if (saved_sp) {
      // Parked in a syscall (a libc syscall site, i.e. unmanaged) -> join as a
      // signalled participant. Everything here is malloc-free and uses no
      // libunwind (see mark_conservative_range): we must not allocate or unwind on
      // a thread parked mid-syscall.
      if (untracked) {
        untracked_join(untracked, tid, epoch, saved_sp, ucontext, true, ALASKA_JOIN_REASON_SIGNAL);
        clear_pending_signals();
        return;
      }
      alaska::thread_tracking::my_state.join_status = ALASKA_JOIN_REASON_SIGNAL;
      if (!on_registered_stack(saved_sp)) {
        park_off_stack(tid, epoch);
        clear_pending_signals();
        return;
      }
      void *sp_hi = alaska::thread_tracking::my_state.stack_top;
      if (!diag_skip_unwind) mark_conservative_range(saved_sp, sp_hi, /*pin*/ true);
      // Stackscan: mark this thread's stack handles present (before parking, so all
      // marks are committed before the orchestrator runs the reclaim callback).
      present_scan_self(saved_sp, nullptr, /*from_systrap=*/true);
      rv_park();  // wait until the orchestrator releases the world
      if (!diag_skip_unwind) mark_conservative_range(saved_sp, sp_hi, /*unpin*/ false);
      clear_pending_signals();
      return;
    }
  }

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

      // Nothing is printed: the signal often lands between polls (the patched poll
      // usually stops the thread first, but not in a long stretch without one), so
      // this is expected, and stdio is no business of a signal handler -- the thread
      // may have stopped holding stdout's lock. A barrier given up on here is
      // reported by the orchestrator.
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

  // A thread that never registered has no stack top on record: it leaves where it
  // stopped for the orchestrator, which scans it with the world stopped.
  if (untracked) {
    untracked_join(untracked, tid, epoch, (void*)ucontext->uc_mcontext.gregs[REG_RSP], ucontext,
                   false, untracked->st.join_status);
    clear_pending_signals();
    for (auto [start, end] : managed_blob_text_regions) {
      __builtin___clear_cache((char*)start, (char*)end);
    }
    return;
  }

  // Conservatively pin this thread's stack + register roots. We deliberately do
  // NOT use the precise, libunwind-based get_pinned_handles here: libunwind is not
  // signal-reentrant -- it holds an internal lock and transiently unblocks signals
  // while unwinding, so a signal landing mid-unwind re-enters this handler and
  // self-deadlocks on that lock (observed as an all-thread hang in
  // get_pinned_handles). The conservative scan is allocation- and unwind-free
  // (exactly like the in-systrap fast path above) and only over-approximates the
  // root set, which is safe for both compaction (handles are relocatable) and the
  // cycle collector (over-pinning only retains garbage, never frees a live object).
  void* sp_lo = (void*)ucontext->uc_mcontext.gregs[REG_RSP];
  // x86-64 SysV red zone: a leaf / non-frame-adjusting function may keep live values --
  // including handles spilled by the compiler -- in the 128 bytes BELOW RSP without moving RSP,
  // and the kernel preserves the interrupted thread's red zone across signal delivery. Scanning
  // only [RSP, stack_top) would miss a handle parked there, so reclaim_dead_handles frees it (it
  // is never marked present) or compaction relocates it (it is never pinned) while the mutator
  // still holds its raw backing pointer -- the residual binarytrees free-list / poison-read
  // crashes. Drop sp_lo by the red zone so the pin scan, present scan, and unpin all cover it.
  // The red zone is within the thread's mapped stack, so this never faults; conservative
  // over-scan only over-retains / over-pins, which is safe for reclaim and compaction alike.
  if (!on_registered_stack(sp_lo)) {
    park_off_stack(tid, epoch);
    clear_pending_signals();
    for (auto [start, end] : managed_blob_text_regions) {
      __builtin___clear_cache((char*)start, (char*)end);
    }
    return;
  }
  static constexpr long kRedZone = 128;
  sp_lo = (void*)((char*)sp_lo - kRedZone);
  void* sp_hi = alaska::thread_tracking::my_state.stack_top;
  mark_conservative_range(sp_lo, sp_hi, /*pin*/ true);
  mark_registers_conservative(ucontext, /*pin*/ true);

  // Stackscan: conservatively mark this thread's stack+register handles present
  // (before parking, so all marks are committed before the reclaim callback runs).
  present_scan_self(sp_lo, ucontext, /*from_systrap=*/false);

  // Park until the orchestrator releases the world, then unpin.
  rv_park();
  mark_registers_conservative(ucontext, /*unpin*/ false);
  mark_conservative_range(sp_lo, sp_hi, /*unpin*/ false);

  clear_pending_signals();

  for (auto [start, end] : managed_blob_text_regions) {
    __builtin___clear_cache((char*)start, (char*)end);
  }
}



// Record this thread's stack top (highest address) once, at join, so the barrier
// can conservatively scan an in-systrap thread (see get_conservative_handles).
// Never from the signal handler: pthread_getattr_np allocates, and reads /proc
// through stdio for the main thread. (The handler's clear_pending_signals used to
// call it again whenever it had failed at join.)
static void record_stack_top(void) {
  if (alaska::thread_tracking::my_state.stack_top) return;
  pthread_attr_t attr;
  if (pthread_getattr_np(pthread_self(), &attr) != 0) return;
  void *addr = nullptr;
  size_t size = 0;
  if (pthread_attr_getstack(&attr, &addr, &size) == 0 && addr) {
    alaska::thread_tracking::my_state.stack_bottom = addr;
    alaska::thread_tracking::my_state.stack_top = (char*) addr + size;
  }
  pthread_attr_destroy(&attr);
}

// The runtime cannot work without its handlers (the default action of SIGUSR2 kills the process at
// the first barrier), so a sigaction that fails is fatal. Not an assert: a build with NDEBUG drops
// the call along with the check. Also called from the handler: no stdio.
static void sigaction_or_die(int sig, const struct sigaction* sa) {
  if (sigaction(sig, sa, NULL) == 0) return;
  char msg[160];
  int n = snprintf(msg, sizeof(msg), "alaska: sigaction(%d) for the barrier failed: %s\n", sig,
      strerror(errno));
  if (n > 0) (void)!write(STDERR_FILENO, msg, n);
  abort();
}

// A thread joins: its stack top and id, and the barrier's handlers.
static void join_init(void) {
  record_stack_top();
  if (!alaska::thread_tracking::my_state.tid)
    alaska::thread_tracking::my_state.tid = syscall(SYS_gettid);
  // How far glibc ends a thread's stack above its thread pointer, the furthest
  // seen (see stack_top_of). Only from a stack glibc made (it ends on a page): one
  // the program gave pthread_attr_setstack ends where it likes. Not the main
  // thread's: its thread pointer is not on its stack.
  uintptr_t tp = (uintptr_t)pthread_self();
  uintptr_t top = (uintptr_t)alaska::thread_tracking::my_state.stack_top;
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
  // handlers (so we can grab the return address), and restart the
  // system call a barrier interrupted (read, accept, ...): the program
  // must not see EINTR for a signal it never asked for.
  sa.sa_flags = SA_SIGINFO | SA_RESTART;
  // Go to the `barrier_signal_handler`
  sa.sa_sigaction = alaska_barrier_signal_handler;
  // Attach this action on two signals:
  sigaction_or_die(SIGILL, &sa);
  sigaction_or_die(SIGUSR2, &sa);
}


static void clear_pending_signals(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));

  // Ignoring a signal while it is pending clears its pending status. Only do this
  // for SIGUSR2 (our barrier signal). Do NOT touch SIGILL: under liballocs it is
  // owned by systrap (our handler is merely chained), so momentarily setting it to
  // SIG_IGN makes liballocs' sigaction interposer drop the chain -- a window in
  // which a concurrent foreign SIGILL aborts. Clearing a pending SIGILL would also
  // discard a real syscall trap. (When liballocs is absent this is still correct:
  // a stray pending SIGILL there would be a genuine fault we should not swallow.)
  sa.sa_handler = SIG_IGN;
  sigaction_or_die(SIGUSR2, &sa);
  // Now, set the handlers up again.
  setup_signal_handlers();
}




// void alaska::barrier::add_self_thread(void) {
//   setup_signal_handlers();
//   alaska::thread_tracking::join();
//   alaska::thread_tracking::my_state.escaped = 0;
// }

// void alaska::barrier::remove_self_thread(void) { alaska::thread_tracking::leave(); }

// Register the CALLING thread as a barrier participant NOW (install its signal handler, record its
// stack top, add it to the registry). alaska_init calls this on the main thread BEFORE creating the
// periodic barrier thread, closing the startup race where the first 50ms barriers fired while the
// main thread was not yet registered -- so the barrier waited for nobody and compacted/relocated
// the still-running, unpinned main thread's objects (the intermittent binarytrees startup crash).
// Idempotent: ThreadRegistry::join keys by pthread_self() and record_stack_top guards on a set top.
extern "C" void alaska_barrier_register_self(void) { alaska::thread_tracking::join(); }

/**
 * This function parses a stackmap emitted from LLVM and pushes all
 * the patch points to
 */
void parse_stack_map(uint8_t* t) {
  alaska::StackMapParser p(t);

  auto currFunc = p.functions_begin();
  size_t recordCount = 0;

  for (auto it = p.records_begin(); it != p.records_end(); it++) {
    auto record = *it;
    std::uintptr_t addr = currFunc->getFunctionAddress() + record.getInstructionOffset();
    if (++recordCount == currFunc->getRecordCount()) {
      currFunc++;
      recordCount = 0;
    }

    if (record.getID() == 'BLOK') {
      block_rets.add(addr);
    }

    if (record.getID() == 'PATC') {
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
    if (record.getID() == 'PATC') {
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


    if (record.getID() == 'HFLT') {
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

    if (record.getID() == 'PATC') {
      pin_map[addr] = psi;
      //       if (record.getID() == 'BLOK') {
      // #ifdef __amd64__
      //         pin_map[addr - 5] = psi;  // TODO(HACK)
      // #endif
      // #ifdef __aarch64__
      //         pin_map[addr - 4] = psi;
      // #endif
      //       }
    }
  }


  patchNop();
}



// A blob is a unit of managed code: a program, or a shared library that may come
// (dlopen) and go (dlclose) while the barrier thread is running. Its constructor
// registers it here and its destructor unregisters it below. Both change tables
// that the orchestrator walks at the start and end of every barrier
// (patchSignal/patchNop), so both hold barrier_lock, which the orchestrator holds
// for the length of a barrier: a registration cannot grow the patch-point vector
// under a walk of it, and a blob cannot go while a barrier that knows of it is
// under way.
void alaska_blob_init(struct alaska_blob_config* cfg) {
  pthread_mutex_lock(&barrier_lock);
  managed_blob_text_regions.push({cfg->code_start, cfg->code_end});

  // Not particularly safe, but we will ignore that for now.
  auto patch_page = (void*)((uintptr_t)cfg->code_start & ~0xFFF);
  size_t size = round_up(cfg->code_end - cfg->code_start, 4096);
  mprotect(patch_page, size + 4096, PROT_EXEC | PROT_READ | PROT_WRITE);

  if (cfg->stackmap) parse_stack_map((uint8_t*)cfg->stackmap);
  pthread_mutex_unlock(&barrier_lock);
}

// Forget a blob whose code is about to be unmapped. Without this the next barrier
// patches its safepoints all the same, and the write lands in memory that is no
// longer there: a SIGSEGV in the barrier thread, up to 50ms after the dlclose.
// (A program that unloads a library as it exits gets away with it almost always,
// the process being gone before the next barrier; on a busy machine it is not.)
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

// This function doesn't really need to exist,
extern "C" void alaska_barrier_poll(void) {
  abort();
  return;
}

extern "C" void alaska_barrier_signal_join(void) {
  alaska_barrier_poll();
}
