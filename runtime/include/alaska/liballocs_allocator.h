/*
 * This file is part of the Alaska Handle-Based Memory Management System
 *
 * liballocs integration: the runtime's calls into libalaska's liballocs allocator
 * (rt/liballocs_allocator.c, built with ALASKA_ENABLE_LIBALLOCS). Each is a no-op
 * when liballocs is not loaded. Weak, so libalaska_core links without it (the
 * gtests); call through a null check. The last two are rt/liballocs_halloc.cpp's.
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Before the runtime maps anything: liballocs is initialised.
void alaska_liballocs_init(void) __attribute__((weak));
// The heap mapping, once, as one bigalloc that alaska's allocator answers for; and
// before unmapping it.
void alaska_liballocs_register_heap(void *start, unsigned long size) __attribute__((weak));
void alaska_liballocs_unregister_heap(void *start) __attribute__((weak));
// A huge object's mapping, from its mapping base, after mapping it and before
// unmapping it. Never with the world stopped, nor in a no-stop region.
void alaska_liballocs_register_huge(void *base, unsigned long mapping_size) __attribute__((weak));
void alaska_liballocs_unregister_huge(void *base) __attribute__((weak));
// Write liballocs' pending allocation site in the new object's trailer, for its type to
// be looked up when asked for, and that its owner holds it (liballocs' manual policy). A
// realloc keeps who holds it; its type is then the realloc's, as with liballocs' own malloc.
void alaska_liballocs_type_object(void *backing_base, int is_realloc) __attribute__((weak));
// Whether objects have lifetime policies: liballocs is loaded, and was built with them.
int alaska_liballocs_lifetimes(void) __attribute__((weak));
// The program frees the object: unless a count still references it (it is then the
// collector's, and keeps the hold), drops the owner's hold, liballocs' manual policy.
// Whether nobody holds it any more, and the caller must free it.
int alaska_liballocs_let_go(void *backing_base, int referenced) __attribute__((weak));
// Whether a lifetime policy other than the owner's holds the object, or the owner let go
// of it already: the collector must leave it. Reads its trailer, so also with the world stopped.
int alaska_liballocs_held(void *backing_base) __attribute__((weak));

// halloc or hcalloc is about to return this new object.
void alaska_liballocs_allocated(void *handle);
// hrealloc is about to return this object; whether the one it was given had a handle.
void alaska_liballocs_reallocated(void *handle, int was_handle);

#ifdef __cplusplus
}
#endif
