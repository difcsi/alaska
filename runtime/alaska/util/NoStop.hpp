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

#include <signal.h>

namespace alaska {

  // The barrier stops a thread wherever its signal lands. A thread stopped while
  // holding a lock that the barrier callback also takes (the internal allocator's,
  // a cycle-candidate shard's) would hang the callback. Such a critical section is
  // a no-stop region: the barrier signal handler returns at once while this depth
  // is non-zero, and marks a stop owed; the outermost region's end then stops the
  // thread for that barrier (no_stop_owed_stop), as a signal there would. A region
  // must be short, must not wait for a lock (acquire waits outside it), and must not
  // wait on anything the orchestrator holds while it gathers the world (the thread
  // caches' locks). Default visibility: the tests read them.
  extern __attribute__((tls_model("initial-exec"), visibility("default"))) thread_local int
      no_stop_depth;
  // Written by the handler, read by the interrupted code, on this thread.
  extern __attribute__((tls_model("initial-exec"), visibility("default"))) thread_local volatile
      sig_atomic_t no_stop_owed;
  __attribute__((noinline, cold, visibility("default"))) void no_stop_owed_stop(void);

  struct NoStopRegion {
    NoStopRegion() { enter(); }
    ~NoStopRegion() { leave(); }
    NoStopRegion(const NoStopRegion &) = delete;
    NoStopRegion &operator=(const NoStopRegion &) = delete;

    // Take `lock` (a ck::mutex) for the rest of the region, waiting for it outside
    // the region: a thread that waits can stop, one that holds it cannot. (In a
    // region within a region it waits inside the outer one.)
    template <typename Lock>
    void acquire(Lock &lock) {
      while (!lock.try_lock()) {
        leave();
        enter();
      }
    }

   private:
    static void enter(void) {
      no_stop_depth++;
      __atomic_signal_fence(__ATOMIC_SEQ_CST);
    }
    static void leave(void) {
      __atomic_signal_fence(__ATOMIC_SEQ_CST);
      if (--no_stop_depth != 0) return;
      __atomic_signal_fence(__ATOMIC_SEQ_CST);
      if (__builtin_expect(no_stop_owed, 0)) no_stop_owed_stop();
    }
  };

}  // namespace alaska
