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

#pragma once


#include <alaska/alaska.hpp>
#include <ck/set.h>
#include <ck/func.h>
#include <pthread.h>


struct AlaskaThreadState {


  // Track the depth of escape of a given thread. If this number is zero,
  // the thread is in 'managed' code and will eventually poll the barrier
  uint64_t escaped;
  // Why did this thread join? Is it joined?
  int join_status;
  // Highest address of this thread's stack (one past the top). Recorded at
  // thread join so the barrier can conservatively scan a thread that was
  // interrupted while parked inside a liballocs/systrap syscall emulation
  // (where unwinding across the nested handler frames is unsafe). 0 if unknown.
  void *stack_top;
  // dev-rc: its lowest address, recorded with stack_top: a stack pointer outside
  // [stack_lo, stack_top) is on a stack the thread made itself (makecontext).
  void *stack_lo;
  // dev-rc: the epoch of the last barrier this thread joined, and left (see the
  // rendezvous in barrier.cpp).
  int joined_epoch;
  int left_epoch;
  // dev-rc: the thread runs only the runtime; the present scan skips it.
  bool holds_no_roots;
  // dev-rc: the thread's id (set at join), and whether a barrier has said it
  // did not stop.
  long tid;
  bool said_no_stop;
  // dev-rc: the barrier whose signal handler it is in (stored first thing), and
  // how many looks in a row that barrier saw it block SIGUSR2 (barrier.cpp).
  int arrived_epoch;
  int blocked_epoch, blocked_looks;
  // dev-rc: its thread pointer (set at join), which a thread clone made without
  // CLONE_SETTLS shares.
  uintptr_t tp;
#define ALASKA_JOIN_REASON_NOT_JOINED -1        // This thread has not joined the barrier.
#define ALASKA_JOIN_REASON_SIGNAL 0        // This thread was signalled.
#define ALASKA_JOIN_REASON_SAFEPOINT 1     // This thread was at a safepoint
#define ALASKA_JOIN_REASON_ORCHESTRATOR 2  // This thread was the orchestrator
#define ALASKA_JOIN_REASON_ABORT 3  // This thread requires the barrier abort (invalid state, for some reason)
};

namespace alaska {
  class HeapPage;
  namespace barrier {

    // Barrier operational lifetime. It is not recommended to use this interface, and
    // instead use `with_barrier` interface below:
    bool begin();
    void end();

    // Initialization and deinitialization
    void init();
    void deinit();



    // The calling thread holds no program roots (see barrier.cpp).
    void holds_no_roots(void);
    // Is the calling thread the process's last but for a main thread that called
    // pthread_exit? (Not from a barrier.)
    bool only_a_dead_main_left(void);
    // fork(): the barrier's lock and the registry's, after every thread cache's
    // (as a barrier takes them), held across it. The child's: the calling thread
    // is its only one, registered if it was, and no barrier is open.
    void fork_prepare(void);
    void fork_parent(void);
    void fork_child(void);

    // Arm (or disarm) the present scan of stacks, registers and globals for the
    // barriers the calling thread runs (REFCOUNT builds; see barrier.cpp).
    void present_scan_arm(bool on);
    // In the callback: did this barrier's scan cover every thread that holds roots?
    bool present_scan_complete(void);
    // In the callback, for compaction (ANCHORAGE builds): did this barrier's
    // scan cover every stopped thread, and what may not move: an object a stopped
    // thread may hold a raw pointer into, a page one may be using or point into.
    bool holds_complete(void);
    bool held(alaska::Mapping *m);
    bool page_held(alaska::HeapPage *page);
    // The page-hold bit for an address (SIZE_MAX outside the heap, or before the
    // first barrier of an ANCHORAGE build). For tests.
    size_t page_hold_index(void *addr);
    // The slots taken so far for threads that never registered. For tests.
    size_t untracked_slots(void);

  }  // namespace barrier
}  // namespace alaska
