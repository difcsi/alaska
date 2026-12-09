/*
 * This file is part of the Alaska Handle-Based Memory Management System
 *
 * liballocs integration: the runtime's calls into libalaska's liballocs allocator
 * (rt/liballocs_allocator.c, built with ALASKA_ENABLE_LIBALLOCS). Each is a no-op
 * when liballocs is not loaded. Weak, so libalaska_core links without it (the
 * gtests); call through a null check.
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Before the runtime maps anything: liballocs is told not to index libalaska's and
// libalaska_core's own mappings, then initialised.
void alaska_liballocs_init(void) __attribute__((weak));
// The heap mapping, once, as one bigalloc that alaska's allocator answers for; and
// before unmapping it.
void alaska_liballocs_register_heap(void *start, unsigned long size) __attribute__((weak));
void alaska_liballocs_unregister_heap(void *start) __attribute__((weak));
// A huge object's mapping, from its mapping base, after mapping it and before
// unmapping it. Never with the world stopped, nor in a no-stop region.
void alaska_liballocs_register_huge(void *base, unsigned long mapping_size) __attribute__((weak));
void alaska_liballocs_unregister_huge(void *base) __attribute__((weak));
// Write the new object's type in its trailer, from liballocs' pending allocation
// site. A realloc from an unknown site keeps the type it had.
void alaska_liballocs_type_object(void *backing_base, int is_realloc) __attribute__((weak));

#ifdef __cplusplus
}
#endif
