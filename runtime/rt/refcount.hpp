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

#include <stddef.h>

namespace alaska {
  class ThreadCache;

  // The refcount runtime's step in a stop-the-world (rt/refcount.cpp): every
  // thread's deferred frees drained, then (GC builds) cycles collected if
  // `collect` and freed, then zero-refcount handles reclaimed. Call it inside
  // with_barrier, on the orchestrator's own cache `tc`, with the present scan
  // armed in a GC build. Returns how many handles the GC freed; the number the
  // collector proved garbage goes to `*proven`.
  size_t gc_in_barrier(alaska::ThreadCache &tc, bool collect, size_t *proven);

  // As with_barrier's `after`, on the same cache, the world running and every
  // thread cache's lock still held: what gc_in_barrier left for then (an older
  // liballocs' free notices, and those frees).
  void gc_after_barrier(alaska::ThreadCache &tc);

  // The free of a handle the GC let go of, which liballocs hands back to
  // alaska_liballocs_free (ALASKA_REL_BARRIER) from within gc_let_go. False when
  // no let-go is in progress.
  bool gc_free_released(void *handle, bool dec_children);
}  // namespace alaska
