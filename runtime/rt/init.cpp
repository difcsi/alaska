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


// This file contains the initialization and deinitialization functions for the
// alaska::Runtime instance, as well as some other bookkeeping logic.

#include <alaska/core/Runtime.hpp>
#include <alaska/alaska.hpp>
#include <rt/barrier.hpp>
#include <rt/refcount.hpp>
#include <alaska/handles/gc_bitmaps.hpp>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <ck/queue.h>
#include <alaska/util/RateCounter.hpp>
#include "alaska/heaps/HeapPage.hpp"

static alaska::Runtime *the_runtime = nullptr;


struct CompilerRuntimeBarrierManager : public alaska::BarrierManager {
  ~CompilerRuntimeBarrierManager() override = default;
  bool begin(void) override { return alaska::barrier::begin(); }
  void end(void) override { alaska::barrier::end(); }
};

static CompilerRuntimeBarrierManager the_barrier_manager;

// Defined in barrier.cpp -- register the calling thread as a barrier participant (handler + stack
// top + registry). Called on the main thread before the periodic barrier thread is created.
extern "C" void alaska_barrier_register_self(void);

// The periodic barrier thread only exists when some service does work inside the
// stop-the-world barrier: refcount reclamation (also covers cycle collection,
// which requires refcount) and/or Anchorage heap compaction. A pure noservice
// build spawns no thread at all.
#define ALASKA_BARRIER_THREAD_ENABLED (ALASKA_ENABLE_REFCOUNT || ALASKA_ENABLE_ANCHORAGE)

#if ALASKA_ENABLE_ANCHORAGE
// ALASKA_NO_COMPACT (a diagnostic): nothing is compacted, by the barrier thread
// or alaska_compact. Read once at load, before the barrier thread starts.
static bool no_compact_on;
__attribute__((constructor(101))) static void compact_read_switch(void) {
  no_compact_on = getenv("ALASKA_NO_COMPACT") != nullptr;
  if (no_compact_on)
    fprintf(stderr,
        "alaska: ALASKA_NO_COMPACT is set: the heap is never compacted (a diagnostic); "
        "unset it to compact\n");
}

// Anchorage, with the world stopped: each sized page's objects slide down over
// its holes. Nothing a stopped thread may be using moves (the barrier's holds),
// nor anything pinned. A reuse cache entry names its object's place, so none may
// be kept (gc_in_barrier flushed them; alaska_compact runs no GC). Returns the
// bytes moved.
static long compact_in_barrier(alaska::Runtime &rt, alaska::ThreadCache &tc) {
#if ALASKA_ENABLE_REUSE_CACHE
  for (auto *tcx : rt.tcs)
    tcx->flush_reuse_cache(tc);
#endif
  if (no_compact_on || !alaska::barrier::holds_complete()) return 0;
  return rt.heap.compact_sizedpages(alaska::barrier::held, alaska::barrier::page_held);
}
#endif

extern "C" unsigned long alaska_compact(void) {
#if ALASKA_ENABLE_ANCHORAGE
  auto &rt = alaska::Runtime::get();
  // Before with_barrier: making a thread cache needs its locks.
  auto *tc = alaska::ThreadCache::current();
  bool ran = false;
  long moved = 0;
  rt.with_barrier([&]() {
    ran = true;
    moved = compact_in_barrier(rt, *tc);
  });
  if (!ran)
    fprintf(stderr,
        "alaska: alaska_compact did nothing: the runtime declined the barrier (a thread did "
        "not stop); call it again later\n");
  return (unsigned long)moved;
#else
  return 0;
#endif
}

#if ALASKA_BARRIER_THREAD_ENABLED

// One period of the barrier thread: every service's work in a single stop-the-world.
// False if the barrier failed (a thread did not stop) and nothing ran.
static bool barrier_tick(alaska::Runtime &rt, alaska::ThreadCache &tc, unsigned long tick) {
#if ALASKA_ENABLE_CYCLE_COLLECTION
  // Have this barrier mark what stacks, registers and globals hold: the reclaim
  // frees only zero-refcount handles not marked, and the collector roots them.
  alaska::barrier::present_scan_arm(true);
#endif
  bool ran = rt.with_barrier(
      [&]() {
#if ALASKA_ENABLE_REFCOUNT
        // Drain every thread's deferred frees, and -- less often, as tracing is
        // more expensive and only pays once candidates have accumulated -- collect
        // cycles and free them, then reclaim zero-refcount handles.
        alaska::gc_in_barrier(tc, /*collect=*/tick % 20 == 0, nullptr);
#endif
#if ALASKA_ENABLE_ANCHORAGE
        // Then Anchorage compacts what is left, in the same stop-the-world.
        compact_in_barrier(rt, tc);
#endif
      },
      [&]() {
#if ALASKA_ENABLE_REFCOUNT
        alaska::gc_after_barrier(tc);
#endif
      });
#if ALASKA_ENABLE_CYCLE_COLLECTION
  alaska::barrier::present_scan_arm(false);
#endif
  return ran;
}

static pthread_t barrier_thread;
// The barrier thread's current wait between barriers, for alaska_barrier_period_ms.
static unsigned long barrier_period_ms = 0;
// Set once at process shutdown (from an atexit handler, which runs before
// _dl_fini/destructors). The barrier thread must stop signalling/barriering
// before any library teardown begins: otherwise it keeps firing SIGUSR2 at
// threads that are already inside exit handlers, and the nested barrier handler
// runs against half-torn-down state. Single writer, single reader.
static volatile sig_atomic_t barrier_thread_should_stop = 0;
static bool barrier_thread_started = false;  // fork_child makes it again
static void start_barrier_thread(void);
static void *barrier_thread_func(void *) {
  bool in_marking_state = true;

  // Make sure this thread owns a thread cache before it ever enters a barrier:
  // lazily creating one needs locks that with_barrier already holds. The reclaim
  // and the cycle collector free through it.
  auto *tc = alaska::ThreadCache::current();
  unsigned long tick = 0;
  alaska::barrier::holds_no_roots();


  // FILE *log = fopen("heaps.csv", "w");
  // fprintf(log, "timestamp,heapid,last_use_ms\n");

  auto boot_time = alaska::now_ms();

  // Seconds between barriers. A failed barrier stopped every other thread for up
  // to a second: after one, wait twice as long, up to kMaxWait, until one runs.
  static constexpr float kWait = 0.050, kMaxWait = 6.4;
  float toWait = kWait;
  int iteration = 0;

#if defined(ALASKA_SWAP_SUPPORT) && defined(ALASKA_FAULT_LOG)
  FILE *log = fopen("faults.csv", "w");
  printf("Logging to faults.csv\n");
  fprintf(log,
          "timestamp,total_objects,total_waiting_faults,total_bytes,bytes_waiting,pct_faults\n");
#endif

  while (!barrier_thread_should_stop) {
    auto &rt = alaska::Runtime::get();
    useconds_t sleep_time = (useconds_t)(toWait * 1000000);
    // In steps of a period, so a backed-off thread still stops at exit promptly.
    for (useconds_t slept = 0; slept < sleep_time && !barrier_thread_should_stop;
         slept += 50000)
      usleep(sleep_time - slept < 50000 ? sleep_time - slept : 50000);
    if (barrier_thread_should_stop) break;

    if (barrier_tick(rt, *tc, tick++))
      toWait = kWait;
    else if (toWait < kMaxWait)
      toWait *= 2;
    __atomic_store_n(&barrier_period_ms, (unsigned long)(toWait * 1000 + 0.5), __ATOMIC_RELAXED);
    // dev-rc: glibc ends the process when its last thread exits, and this thread
    // would keep it from ever being the last: once main has called pthread_exit and
    // every other thread has ended, end it as glibc would (no thread is left to
    // take a SIGTERM: this one blocks it). Every half second.
    if (tick % 10 == 0 && alaska::barrier::only_a_dead_main_left()) {
      barrier_thread_should_stop = 1;
      sigset_t none;
      sigemptyset(&none);
      pthread_sigmask(SIG_SETMASK, &none, nullptr);
      exit(0);
    }
    continue;

#ifdef ALASKA_SWAP_SUPPORT
    uint64_t old_heaps = 0;
    uint64_t total_heaps = 0;
    uint64_t young_heaps = 0;
    auto start = alaska_timestamp();

    rt.with_barrier([&]() {
      auto now = alaska::now_ms();
      auto timestamp = now - boot_time;

      int i = 0;
      uintptr_t heap_start = (uintptr_t)rt.heap.base_pointer();
      auto old_cutoff = now - (sleep_time / 2) / 1000;

      rt.heap.for_each_page([&](alaska::HeapPage *page) {
        uintptr_t page_addr = (uintptr_t)page->start();
        uintptr_t page_index = (page_addr - heap_start) / alaska::page_size;
        total_heaps++;
        if (page->time_of_last_use > old_cutoff) {
          young_heaps++;
        }
      });

      iteration += 1;
      bool is_marking = false;
      if (iteration == 15) {
        is_marking = true;
        iteration = 0;
      }

      uint64_t total_faults_waiting = 0;
      uint64_t total_objects = 0;

      uint64_t hfps = rt.handle_faults.digest();
      float mhfps = hfps / 1e6;


      uint64_t total_faults_waiting_bytes = 0;
      uint64_t total_objects_bytes = 0;
      rt.heap.for_each_page([&](alaska::HeapPage *page) {
        for (auto *obj : page->objects()) {
          if (!obj->is_active()) continue;
          total_objects++;
          size_t size = obj->real_object_size();
          total_objects_bytes += size;
          auto *mapping = obj->get_mapping();
          if (mapping->fault_pending()) {
            total_faults_waiting++;
            total_faults_waiting_bytes += size;
          }
        }
      });


      float pct_waiting =
          total_objects > 0 ? (total_faults_waiting * 100.0f) / total_objects : 0.0f;
      alaska::printf(
          "Objects waiting for fault resolution: %zu/%zu (%.2f%%) %10f MHF/S\n",
          total_faults_waiting, total_objects, pct_waiting, mhfps);
      // fprintf(log, "%lu,%lu,%lu,%lu,%lu,%.2f\n", timestamp, total_objects, total_faults_waiting,
      //         total_objects_bytes, total_faults_waiting_bytes, pct_waiting);
#ifdef ALASKA_FAULT_LOG
      fflush(log);
#endif




      // auto *swap = rt.get_swap_space();
      // if (swap) {
      //   FILE* debug = fopen("swap_debug.txt", "w");
      //   swap->debug_dump(debug);
      //   fclose(debug);
      //   for (auto *page : rt.heap.get_aging_pages()) {
      //     if (page->time_of_last_use > old_cutoff) break;

      //     old_heaps++;
      //     rt.heap.promote_to_elderly(*page);

      //     // now that that page is old, we should mark all the objects in it as
      //     // invalid (so we fault on it!)
      //     for (auto *obj : page->objects()) {
      //       if (!obj->is_active()) continue;

      //       // Temporary thrashing protection
      //       if (obj->localized) continue;

      //       auto *mapping = obj->get_mapping();
      //       if (mapping->is_pinned()) continue;

      //       swap->swap_out(mapping);
      //     }
      //   }
      // }



      for (auto *page : rt.heap.get_aging_pages()) {
        if (page->time_of_last_use > old_cutoff) break;

        old_heaps++;
        rt.heap.promote_to_elderly(*page);

        // now that that page is old, we should mark all the objects in it as
        // invalid (so we fault on it!)
        for (auto *obj : page->objects()) {
          if (!obj->is_active()) continue;

          // Temporary thrashing protection
          if (obj->localized) continue;

          auto *mapping = obj->get_mapping();
          if (mapping->is_pinned()) continue;

          obj->localized = true;
          obj->get_mapping()->set_fault_pending(true);
          obj->get_mapping()->set_access_traced(true);
        }
      }

      // fflush(log);
    });


    auto end = alaska_timestamp();
    auto duration_ns = end - start;
    // alaska::printf("Barrier took %10.2fms o:%lu y:%lu t:%lu\n", duration_ns / 1e6, old_heaps,
    //                young_heaps, total_heaps);
#endif
  }

  return NULL;
}

// Runs at the very start of normal process shutdown (atexit, before _dl_fini).
// Quiesce the periodic barrier so no barrier / SIGUSR2 traffic overlaps library
// teardown. The thread observes the flag on its next wakeup; if it happens to be
// mid-barrier, the join below still completes because this thread can service
// the in-flight SIGUSR2 (runtime state is still intact here).
static void alaska_stop_barrier_thread(void) {
  barrier_thread_should_stop = 1;
  pthread_join(barrier_thread, NULL);
#if ALASKA_ENABLE_DEFER_RC
  // The increments logged since the last barrier, so the counts at exit (the event
  // dump) are whole. In a barrier: another thread may still be appending to its log.
  auto &rt = alaska::Runtime::get();
  alaska::ThreadCache::current();  // before with_barrier: making one needs its locks
  bool ran = rt.with_barrier([&]() {
    for (auto *tcx : rt.tcs)
      tcx->drain_inc_locked();
  });
  if (!ran)
    fprintf(stderr,
        "alaska: the increments logged since the last barrier were not applied at exit (a "
        "thread did not stop): the counts at exit are short by them\n");
#endif
}

// The barrier thread runs no program code: a program's signal handler must not
// run on it (the present scan skips its stack). It takes only the barrier's
// signal and the ones a fault raises; it is created with the rest blocked.
static void start_barrier_thread(void) {
  sigset_t only, old;
  sigfillset(&only);
  static const int kTaken[] = {SIGUSR2, SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGTRAP, SIGABRT};
  for (int sig : kTaken)
    sigdelset(&only, sig);
  pthread_sigmask(SIG_BLOCK, &only, &old);
  barrier_period_ms = 50;  // before the thread runs: a reader at startup sees it
  pthread_create(&barrier_thread, NULL, barrier_thread_func, NULL);
  pthread_setname_np(barrier_thread, "alaska-barrier");  // named before main runs
  pthread_sigmask(SIG_SETMASK, &old, NULL);
  barrier_thread_started = true;
}
#endif  // ALASKA_BARRIER_THREAD_ENABLED

// fork(): every lock of the runtime is taken before the fork, in the order code
// nests them (a barrier's order first: so a fork waits for a barrier to end, and
// none starts across it), and released after it, in the parent and the child
// alike, so the child finds every structure whole and no lock held by a thread it
// does not have. The child's other threads are gone: the registry keeps the
// calling thread alone, and the barrier thread, if the parent had one, is made
// again (glibc has reset its own state, malloc's and the thread stacks', before
// it runs a child handler). Their caches stay, as a stopped thread's do: the
// child's barriers drain their queues and logs. glibc runs no handler for vfork
// or posix_spawn, whose child shares the parent's memory till it execs.
// Not for a fork from a signal handler that interrupted the runtime on this
// thread inside one of these locks: it waits for itself, as glibc's malloc does.
// A child of a multithreaded fork sees what the other threads were doing as they
// were: a pointer another thread had stored and not yet counted is uncounted.
static void fork_prepare(void) {
  auto &rt = alaska::Runtime::get();
  alaska::thread_cache_fork_lock();
  rt.fork_lock_thread_caches();
  alaska::barrier::fork_prepare();
  rt.fork_lock_allocators();
}

static void fork_parent(void) {
  auto &rt = alaska::Runtime::get();
  rt.fork_unlock_allocators();
  alaska::barrier::fork_parent();
  rt.fork_unlock_thread_caches();
  alaska::thread_cache_fork_unlock();
}

static void fork_child(void) {
  auto &rt = alaska::Runtime::get();
  rt.fork_unlock_allocators();
  alaska::barrier::fork_child();
  rt.fork_unlock_thread_caches();
  alaska::thread_cache_fork_unlock();
#if ALASKA_BARRIER_THREAD_ENABLED
  if (barrier_thread_started && !barrier_thread_should_stop) start_barrier_thread();
#endif
}

extern "C" unsigned long alaska_barrier_period_ms(void) {
#if ALASKA_BARRIER_THREAD_ENABLED
  return __atomic_load_n(&barrier_period_ms, __ATOMIC_RELAXED);
#else
  return 0;
#endif
}


#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

static pthread_t cmd_thread;
static void *cmd_thread_function(void *arg) {
  int port = (int)(intptr_t)arg;
  int sockfd;
  struct sockaddr_in servaddr, cliaddr;

  if ((sockfd = socket(AF_INET, SOCK_DGRAM, 0)) < 0) {
    perror("socket creation failed");
    return NULL;
  }

  memset(&servaddr, 0, sizeof(servaddr));
  memset(&cliaddr, 0, sizeof(cliaddr));

  servaddr.sin_family = AF_INET;
  servaddr.sin_addr.s_addr = inet_addr("127.0.0.1");
  servaddr.sin_port = htons(port);

  if (bind(sockfd, (const struct sockaddr *)&servaddr, sizeof(servaddr)) < 0) {
    perror("bind failed");
    return NULL;
  }
  printf("Alaska Runtime listening on 127.0.0.1:%d\n", port);

  char buffer[1024];
  while (true) {
    socklen_t len = sizeof(cliaddr);
    int n = recvfrom(sockfd, (char *)buffer, 1024, MSG_WAITALL, (struct sockaddr *)&cliaddr, &len);
    if (n < 0) {
      perror("recvfrom");
      continue;
    }

    while (n > 0 && (buffer[n - 1] == '\n' || buffer[n - 1] == '\r')) {
      n--;
    }

    buffer[n] = '\0';
    // hexdump the buffer
    for (int i = 0; i < n; i++) {
      printf("%02x ", buffer[i]);
    }
    printf("\n");

    // printf("Client : %s\n", buffer);
    //
    if (strcmp(buffer, "dump") == 0) {
      auto &rt = alaska::Runtime::get();
      bool ran = rt.with_barrier([&]() {
        auto &ht = rt.handle_table;
        FILE *out = fopen("dump.bin", "wb");
        ht.for_each_handle([&](alaska::Mapping *h) {
          uint64_t hid = h->handle_id();
          auto header = alaska::ObjectHeader::from(h);
          uint64_t size = header->object_size();
          fwrite(&hid, sizeof(hid), 1, out);
          fwrite(&size, sizeof(size), 1, out);
          fwrite(header->data(), size, 1, out);
        });
        fclose(out);
        return;
      });

      if (ran) {
        const char *response = "success\n";
        sendto(sockfd, response, strlen(response), MSG_CONFIRM, (const struct sockaddr *)&cliaddr,
               len);
      } else {
        const char *response = "failed\n";
        sendto(sockfd, response, strlen(response), MSG_CONFIRM, (const struct sockaddr *)&cliaddr,
               len);
      }
      continue;
    }

    if (strcmp(buffer, "tc") == 0) {
      auto &rt = alaska::Runtime::get();
      char *out_buf = nullptr;
      size_t out_size = 0;
      FILE *mem = open_memstream(&out_buf, &out_size);

      rt.tcs_lock.lock();
      for (auto *tc : rt.tcs) {
        tc->dump_info(mem);
      }
      rt.tcs_lock.unlock();

      fflush(mem);
      fclose(mem);

      sendto(sockfd, out_buf, out_size, MSG_CONFIRM, (const struct sockaddr *)&cliaddr, len);
      free(out_buf);
    } else if (strcmp(buffer, "ping") == 0) {
      const char *response = "pong";
      sendto(sockfd, response, strlen(response), MSG_CONFIRM, (const struct sockaddr *)&cliaddr,
             len);
    } else {
      printf("Unknown command: %s\n", buffer);
    }
  }

  return NULL;
}


#include <fcntl.h>
#include <sys/mman.h>
#include <alaska/dwarf/dwarf_parser.h>


void __attribute__((constructor(102))) alaska_init(void) {
  alaska::Configuration config;

  // Allocate the runtime simply by creating a new instance of it. Everywhere
  // we use it, we will use alaska::Runtime::get() to get the singleton instance.
  the_runtime = new alaska::Runtime(config);
  // Attach the runtime's barrier manager
  the_runtime->barrier_manager = &the_barrier_manager;
#if ALASKA_ENABLE_CACHE_PROBE
  // Allocate the cache-probe state now that the handle table (and its fixed base
  // address) exists. The probe fires from Mapping::inc/dec_refcount thereafter.
  alaska::events::cache_probe_init();
#endif
#if ALASKA_ENABLE_EVENT_COUNTERS
  // Dump the measurement counters on the way out. Registered first so it runs
  // LAST (atexit is LIFO).
  atexit(alaska_events_dump);
#endif
  // Trigger the current() bootstrap swap now so the hot path skips init checks.
  alaska::ThreadCache::current();
#if ALASKA_ENABLE_CYCLE_COLLECTION
  alaska::gc::nullcount_reserve();  // not first from a decrement in a barrier
#endif
  pthread_atfork(fork_prepare, fork_parent, fork_child);
#if ALASKA_BARRIER_THREAD_ENABLED
  if (getenv("ALASKA_NO_BARRIER_THREAD") == nullptr) {
    // Register THIS (main) thread as a barrier participant BEFORE the periodic barrier thread
    // exists. Otherwise the first ticks can fire while the main thread's own registration
    // constructor hasn't run yet, so the barrier waits for nobody and reclaims the running main
    // thread's objects.
    alaska_barrier_register_self();
    start_barrier_thread();
    atexit(alaska_stop_barrier_thread);
  } else {
    // Nothing then reclaims on its own: say so (the program may call it by hand).
#if ALASKA_ENABLE_CYCLE_COLLECTION
    fprintf(stderr,
        "alaska: ALASKA_NO_BARRIER_THREAD is set: zero-refcount handles and garbage cycles "
        "are freed, and deferred frees drained, only by alaska_refcount_reclaim() and "
        "alaska_collect_cycles(); unset it to have the barrier thread do it every 50 ms\n");
#elif ALASKA_ENABLE_REFCOUNT
    fprintf(stderr,
        "alaska: ALASKA_NO_BARRIER_THREAD is set: deferred frees drain only when a queue "
        "fills or by alaska_refcount_reclaim(); unset it to have the barrier thread drain "
        "them every 50 ms\n");
#endif
  }
#endif

  char *port_env = getenv("ALASKA_CMD_PORT");
  if (port_env) {
    int port = atoi(port_env);
    pthread_create(&cmd_thread, NULL, cmd_thread_function, (void *)(intptr_t)port);
  }
}

void __attribute__((destructor)) alaska_deinit(void) {}
