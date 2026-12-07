/*
 * This file is part of the Alaska Handle-Based Memory Management System
 *
 * Copyright (c) 2024, Nick Wanninger <ncw@u.northwestern.edu>
 * Copyright (c) 2024, The Constellation Project
 * All rights reserved.
 *
 */
/** This is free software.  You are permitted to use, redistribute,
 * and modify it as specified in the file "LICENSE".
 */

#include <alaska/core/Runtime.hpp>
#include <alaska/heaps/SizedPage.hpp>
#include <alaska/heaps/SizeClass.hpp>
#include <alaska/util/Logger.hpp>
#include <alaska/util/SizedAllocator.hpp>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <ck/template_lib.h>

namespace alaska {

  // ALASKA_COMPACT_VERIFY, read once at load as every switch is: compact() runs
  // with the world stopped, where getenv could race a stopped setenv.
  static bool compact_verify = false;
  __attribute__((constructor(101))) static void read_compact_verify(void) {
    compact_verify = getenv("ALASKA_COMPACT_VERIFY") != nullptr;
  }



  SizedPage::~SizedPage() { return; }


  long SizedPage::extend(long count) {
    FTR_SCOPE("Extend");
    size_t real_size = this->object_size + sizeof(ObjectHeader);
    long extended_count = 0;
    off_t start = (off_t)bump_next;
    off_t end = start + real_size * count;
    if (end > (off_t)objects_end) end = (off_t)objects_end;
    bump_next = (void *)end;

    for (off_t o = end - real_size; o >= start; o -= real_size) {
      freelist.free_local((SizePageBlock *)o);
      extended_count++;
    }

    return extended_count;
  }

  __attribute__((noinline))  // Don't inline this function, we want it to be a slow path.
  void *SizedPage::alloc_slow(const alaska::Mapping &m, alaska::AlignedSize size) {
    FTR_FUNCTION();

    // 1. Bump-allocate one slot directly — prefer fresh memory, touch only what we need.
    size_t real_size = object_size + sizeof(ObjectHeader);
    if ((char *)bump_next + real_size <= (char *)objects_end) {
      auto *block = (SizePageBlock *)bump_next;
      bump_next = (char *)bump_next + real_size;
      auto &header = block->header;
      header.set_mapping(&m);
      // Store the rounded size (object_size), not the requested size.
      // This ensures ObjectIterator uses correct offsets when walking objects.
      header.set_object_size(object_size);
      return header.data();
    }

    // 2. Bump exhausted — swap remote_free into local_free and retry.
    freelist.swap();
    if (freelist.has_local_free()) return alloc(m, size);

    // 3. Truly out of space.
    return nullptr;
  }

  void *SizedPage::alloc(const alaska::Mapping &m, alaska::AlignedSize size) {
    SizePageBlock *p = freelist.pop();
    if (unlikely(p == nullptr)) {
      return alloc_slow(m, size);
    }

    auto &header = p->header;
    header.set_mapping(&m);
    // Store the rounded size (object_size), not the requested size.
    // This ensures ObjectIterator uses correct offsets when walking objects.
    header.set_object_size(object_size);

    return p->header.data();
  }



  void SizedPage::set_size_class(int cls) {
    this->size_class = cls;

    // The size of the object.
    this->object_size = alaska::class_to_size(this->size_class);
    // The size of the block, which includes the header
    size_t real_size = this->object_size + sizeof(ObjectHeader);
    // The number of objects (and headers) that can fit in this page.

    size_t byte_capacity = memory_end() - memory_start();
    this->capacity = byte_capacity / real_size;

    void *objects = (void *)this->memory_start();


    this->objects_start = this->bump_next = objects;
    // the number of objects in this array
    this->objects_end = (void *)((uintptr_t)objects + (capacity * real_size));

    // alaska::printf("SizedPage<%lu> created with %zu objects of size %zu  (%p)\n",
    // this->object_size, this->capacity, real_size, this); alaska::printf("   %016lx to %016lx\n",
    // memory_start(), this->memory_end()); alaska::printf("   %016lx to %016lx\n",
    // (uintptr_t)this->objects_start, (uintptr_t)this->objects_end);

    // alaska::printf("  header: %016lx, owned by %016lx, this: %p\n", (uintptr_t)this->header(),
    // this->header()->owner, this);


    freelist = ShardedFreeList<SizePageBlock>();
  }



  long SizedPage::bump_age(void) {
    long count = 0;
    size_t real_object_size = this->object_size + sizeof(ObjectHeader);
    for (void *p = (void *)this->memory_start(); p < this->bump_next;
         p = (void *)((uintptr_t)p + real_object_size)) {
      auto obj = (ObjectHeader *)WORD_ALIGNED(p);
#ifdef ALASKA_SWAP_SUPPORT
      auto m = obj->get_mapping();
      if (m) {
        m->set_fault_pending(false);
      }
#endif
      count++;
    }
    return count;
  }


  // A two-finger compaction of the slots below the bump pointer: the left finger
  // finds a free slot, the right one (from the top down) an object that may move,
  // and the object slides down into the hole. When they meet, every object that
  // could move sits below every hole it could fill:
  //  [###_##_#P#__#_#_#__#]  ->  [#######P###_________]
  // The bump pointer drops to just above the highest object left, and the holes
  // below it, beside the objects that stayed, make up the new free list.
  //
  // An object moves only if its mapping names it back (a slot an allocation has
  // taken but not mapped yet, or that hrealloc fills, does not), is not pinned,
  // and `held` (the barrier's, the objects a stopped thread may hold a raw pointer
  // into) does not hold it. With the world stopped; the caller makes sure no
  // stopped thread is in the middle of this page's free lists (Heap::compact_sizedpages).
  //
  // This function then returns how many objects it moved
  long SizedPage::compact(bool (*held)(alaska::Mapping *)) {
    // No free slot: no hole below the bump pointer.
    if (!freelist.has_any_free()) return 0;

    size_t real_size = object_size + sizeof(ObjectHeader);
    long count = ((uintptr_t)bump_next - (uintptr_t)objects_start) / real_size;
    auto slot = [&](long i) {
      return (ObjectHeader *)((uintptr_t)objects_start + i * real_size);
    };
    auto movable = [&](ObjectHeader *h) {
      if (!is_allocated(h)) return false;
      alaska::Mapping *m = h->get_mapping();
      if (m->get_pointer() != h->data() || m->is_pinned()) return false;
      return held == nullptr || !held(m);
    };

    long moved_objects = 0;
    long left = 0, right = count - 1;
    while (true) {
      while (left < right && is_allocated(slot(left))) left++;
      while (right > left && !movable(slot(right))) right--;
      if (left >= right) break;

      auto *from = slot(right), *to = slot(left);
      alaska::Mapping *m = from->get_mapping();
      memcpy(to->data(), from->data(), object_size);
      to->header_data = from->header_data;
      m->set_pointer(to->data());
      from->handle_id = 0;
      // A stale read of the old place shows up as this, not as plausible data.
      memset(from->data(), 0xF0, object_size);
      moved_objects++;
      left++, right--;
    }

    // The holes left below the highest object are the free list; the bump pointer
    // hands out the rest. Lowest address first.
    long top = count;
    while (top > 0 && !is_allocated(slot(top - 1))) top--;
    freelist.reset();
    for (long i = top - 1; i >= 0; i--)
      if (!is_allocated(slot(i))) freelist.free_local(slot(i));
    bump_next = slot(top);

    // ALASKA_COMPACT_VERIFY=1 (diagnostic): no object above the bump pointer, no
    // object on the free list, and no two slots naming one mapping. Says so only
    // on a breach (write(2): the world is stopped).
    if (unlikely(compact_verify)) {
      auto say = [&](const char *what, long i) {
        char msg[160];
        int n = snprintf(msg, sizeof(msg), "[compact-verify] %s page=%p slot=%ld bump=%ld moved=%ld\n",
            what, (void *)this, i, top, moved_objects);
        if (n > 0) (void)!write(STDERR_FILENO, msg, n);
      };
      for (long i = top; i < count; i++)
        if (is_allocated(slot(i))) say("LIVE-ABOVE-BUMP", i);
      for (auto *b = freelist.peek(); b != nullptr; b = b->getNext())
        if (is_allocated(&b->header)) say("LIVE-ON-FREELIST", ((uintptr_t)b - (uintptr_t)objects_start) / real_size);
      for (long i = 0; i < top; i++) {
        auto *h = slot(i);
        if (!is_allocated(h)) continue;
        void *p = h->get_mapping()->get_pointer();
        if (p != h->data() && header_containing(p) != nullptr) say("MAPPING-NAMES-OTHER-SLOT", i);
      }
    }

    return moved_objects;
  }


}  // namespace alaska
