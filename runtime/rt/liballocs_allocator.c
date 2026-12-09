/*
 * This file is part of the Alaska Handle-Based Memory Management System
 *
 * liballocs integration: libalaska's own liballocs allocator.
 *
 * Defines __alaska_heap_allocator, registers alaska's heap (one bigalloc) and its
 * huge objects with liballocs, and types each object at allocation by writing its
 * trailing `struct insert` (with_type). Queries read base and size from alaska's
 * page table and the type from the trailer: no side table, no lock.
 *
 * Built only with ALASKA_ENABLE_LIBALLOCS, against liballocs' headers. Every
 * liballocs symbol is referenced weakly, so with liballocs not loaded none of this
 * runs. Nothing here may call liballocs while the barrier has the world stopped.
 */
