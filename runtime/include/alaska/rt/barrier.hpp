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
  // Lowest address of the same stack, 0 if unknown.
  void *stack_bottom;
  // The thread's kernel id (set at join), by which the barrier lists it, names a
  // thread that did not stop, and tells a thread it never registered apart.
  long tid;
  bool said_no_stop;
  // The barrier whose signal handler it is in (stored first thing), and how many
  // looks in a row that barrier saw it block SIGUSR2 (barrier.cpp).
  unsigned long arrived_epoch, blocked_epoch;
  int blocked_looks;
  // Its thread pointer (set at join), which a thread clone made without
  // CLONE_SETTLS shares.
  uintptr_t tp;
#define ALASKA_JOIN_REASON_NOT_JOINED -1        // This thread has not joined the barrier.
#define ALASKA_JOIN_REASON_SIGNAL 0        // This thread was signalled.
#define ALASKA_JOIN_REASON_SAFEPOINT 1     // This thread was at a safepoint
#define ALASKA_JOIN_REASON_ORCHESTRATOR 2  // This thread was the orchestrator
#define ALASKA_JOIN_REASON_ABORT 3  // This thread requires the barrier abort (invalid state, for some reason)
};

namespace alaska {
  namespace barrier {

    // Barrier operational lifetime. It is not recommended to use this interface, and
    // instead use `with_barrier` interface below:
    bool begin();
    void end();

    // Initialization and deinitialization
    void init();
    void deinit();



    void get_pinned_handles(ck::set<void *> &out);

    // fork(): the barrier's lock and the registry's, after every thread cache's (as
    // a barrier takes them), held across it. In the child the calling thread is the
    // only one, registered if it was, and no barrier is open.
    void fork_prepare(void);
    void fork_parent(void);
    void fork_child(void);

  }  // namespace barrier
}  // namespace alaska
