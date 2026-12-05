/*
 * This file is part of the Alaska Handle-Based Memory Management System
 *
 * Copyright (c) 2024, Nick Wanninger <ncw@u.northwestern.edu>
 * Copyright (c) 2024, The Constellation Project
 * All rights reserved.
 *
 * This is free software.  You are permitted to use, redistribute,
 * and modify it as specified in the file "LICENSE".
 */

#pragma once

namespace alaska {

  // The barrier stops a thread wherever its signal lands. A thread stopped while
  // holding a lock that the barrier callback also takes (the internal allocator's,
  // a cycle-candidate shard's) would hang the callback. Such a critical section is
  // a no-stop region: the barrier signal handler returns at once while this depth
  // is non-zero, and the orchestrator signals the thread again a millisecond later,
  // by when it has left. A region must be short and must not wait on anything the
  // orchestrator holds while it gathers the world (the thread caches' locks).
  extern __attribute__((tls_model("initial-exec"))) thread_local int no_stop_depth;

  struct NoStopRegion {
    NoStopRegion() {
      no_stop_depth++;
      __atomic_signal_fence(__ATOMIC_SEQ_CST);
    }
    ~NoStopRegion() {
      __atomic_signal_fence(__ATOMIC_SEQ_CST);
      no_stop_depth--;
    }
    NoStopRegion(const NoStopRegion &) = delete;
    NoStopRegion &operator=(const NoStopRegion &) = delete;
  };

}  // namespace alaska
