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

// The barrier stops a thread wherever its signal lands. A thread stopped while
// holding a lock that the barrier callback also takes (the internal allocator's,
// a cycle-candidate shard's, the huge allocator's) would hang the callback. Such
// a critical section is a no-stop region: the barrier signal handler returns at
// once while this depth is non-zero, and the orchestrator signals the thread
// again a millisecond later, by when it has left. A region must be short and must
// not wait on anything the orchestrator holds while it gathers the world (the
// thread caches' locks). Locks the orchestrator takes BEFORE signalling (the
// thread caches', tcs_lock, the thread registry's, barrier_lock) need none of this.
//
// C-visible: liballoc.c, where it is defined, enters a region around its lock.

#ifdef __cplusplus
extern "C" {
#endif

extern __attribute__((tls_model("initial-exec"))) __thread int alaska_no_stop_depth;

static inline void alaska_no_stop_enter(void) {
  alaska_no_stop_depth++;
  __atomic_signal_fence(__ATOMIC_SEQ_CST);
}

static inline void alaska_no_stop_leave(void) {
  __atomic_signal_fence(__ATOMIC_SEQ_CST);
  alaska_no_stop_depth--;
}

#ifdef __cplusplus
}

namespace alaska {
  struct NoStopRegion {
    NoStopRegion() { alaska_no_stop_enter(); }
    ~NoStopRegion() { alaska_no_stop_leave(); }
    NoStopRegion(const NoStopRegion &) = delete;
    NoStopRegion &operator=(const NoStopRegion &) = delete;
  };
}  // namespace alaska
#endif
