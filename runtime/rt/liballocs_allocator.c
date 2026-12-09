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

#define _GNU_SOURCE
#include <elf.h>
#include <link.h>
#include <stdint.h>
#include <sys/auxv.h>
#include <unistd.h>
#include <liballocs.h>
#include <pageindex.h>
#include <malloc-meta.h>
#include <alaska/liballocs_allocator.h>

#pragma weak __liballocs_global_init
#pragma weak __liballocs_exclude_mmaps_from_object
#pragma weak __liballocs_new_bigalloc
#pragma weak __liballocs_delete_bigalloc_at
#pragma weak __lookup_bigalloc_from_root
#pragma weak __liballocs_find_allocsite_entry_at
#pragma weak __liballocs_allocsite_id
#pragma weak __liballocs_alaska_lifetime_free
#pragma weak __mmap_allocator
#pragma weak __liballocs_err_unindexed_heap_object
#pragma weak __liballocs_err_unrecognised_alloc_site

/* rt/liballocs_export.cpp, core/liballoc.c */
extern void *alaska_object_base(void *backing);
extern unsigned long alaska_object_size(void *backing);
extern unsigned long alaska_object_requested_size(void *backing);
extern int alaska_stopped_the_world(void);
extern void *alaska_internal_malloc(size_t);

/* As Heap.hpp. The heap is one bigalloc; liballocs' are at most BIGGEST_SANE_BIGALLOC
 * (the configure step checks this too). */
#ifndef HEAP_SIZE_SHIFT_FACTOR
#define HEAP_SIZE_SHIFT_FACTOR 33
#endif
_Static_assert(HEAP_SIZE_SHIFT_FACTOR <= 39 && (1ull << HEAP_SIZE_SHIFT_FACTOR) <= BIGGEST_SANE_BIGALLOC,
	"alaska's heap must fit in one liballocs bigalloc: HEAP_SIZE_SHIFT_FACTOR at most 39");
_Static_assert(ALASKA_LIBALLOCS_INSERT_RESERVE >= sizeof (struct insert),
	"each object's trailer holds a struct insert");

/* liballocs is loaded and initialised: set once, by alaska_liballocs_init. */
static _Bool live;
/* We asked liballocs to leave our mappings be. */
static _Bool excluded;

/* Anything here that can call liballocs (registration, a site cache miss) must not
 * run in the barrier, which has the world stopped: a stopped thread may hold liballocs'
 * lock. write(2), not stdio, for the same reason. */
static void not_stopped(void)
{
	static const char msg[] = "alaska: libalaska's liballocs allocator was called from the "
		"barrier, with the world stopped, where it may deadlock on a lock a stopped thread holds\n";
	if (!alaska_stopped_the_world()) return;
	(void)!write(STDERR_FILENO, msg, sizeof msg - 1);
	abort();
}

/* Is pc in the main program? Excluding the main program would hide all its mmaps. */
static _Bool in_main_program(const void *pc)
{
	const ElfW(Phdr) *ph = (const ElfW(Phdr) *) getauxval(AT_PHDR);
	unsigned long n = getauxval(AT_PHNUM);
	uintptr_t bias = 0;
	for (unsigned long i = 0; ph && i < n; ++i)
		if (ph[i].p_type == PT_PHDR) bias = (uintptr_t) ph - ph[i].p_vaddr;
	for (unsigned long i = 0; ph && i < n; ++i)
		if (ph[i].p_type == PT_LOAD && (uintptr_t) pc - bias - ph[i].p_vaddr < ph[i].p_memsz) return 1;
	return 0;
}

void alaska_liballocs_init(void)
{
	if (live) return;
	/* Our own mappings (the heap, huge objects, the handle table, ...), from libalaska
	 * and libalaska_core. The heap and huge objects we register ourselves. Whether or
	 * not liballocs is initialised yet (the call works before), and before its init
	 * scans the mappings there are. */
	if (!excluded && &__liballocs_exclude_mmaps_from_object)
	{
		excluded = 1;
		if (!in_main_program(&alaska_liballocs_init))
			__liballocs_exclude_mmaps_from_object(&alaska_liballocs_init);
		if (!in_main_program(&alaska_internal_malloc))
			__liballocs_exclude_mmaps_from_object(&alaska_internal_malloc);
	}
	if (!&__liballocs_global_init) return;
	/* With libalaska a DT_NEEDED of the program our constructor runs before liballocs'
	 * own; its init is safe to call early, and only once. */
	if (!__liballocs_is_initialized) __liballocs_global_init();
	/* Not with liballocs_dummyweaks.so alone, which never initialises. */
	if (!&__liballocs_is_initialized || !__liballocs_is_initialized) return;
	live = 1;
}

/* A mapping of ours as a bigalloc of the mmap allocator's, which alaska's allocator
 * suballocates. liballocs does not index our mappings, so there is none yet, unless
 * it saw the mapping before we excluded ourselves. The bigalloc is published before
 * we can set its suballocator (new_bigalloc takes none): a query in between gets the
 * mmap allocator's answer, the whole mapping, and none can come before we hand out
 * the mapping's objects anyway. */
static void register_mapping(void *start, unsigned long size)
{
	not_stopped();
	struct big_allocation *b = __lookup_bigalloc_from_root(start, &__mmap_allocator, NULL);
	if (b && (b->begin != start || (char *) b->end != (char *) start + size))
	{
		static const char msg[] = "alaska: liballocs has a bigalloc over a mapping of ours that "
			"is not the mapping (it indexed a mapping of ours before we asked it not to, and "
			"did not see that go): queries on the new mapping's objects will find nothing. "
			"Fix: alaska_liballocs_init must run before the runtime maps anything\n";
		(void)!write(STDERR_FILENO, msg, sizeof msg - 1);
		return;
	}
	if (!b) b = __liballocs_new_bigalloc(start, size, NULL, NULL, NULL, &__mmap_allocator);
	if (!b)
	{
		static const char msg[] = "alaska: liballocs refused a bigalloc for a mapping of ours; "
			"queries on its objects will find nothing\n";
		(void)!write(STDERR_FILENO, msg, sizeof msg - 1);
		return;
	}
	b->suballocator = &__alaska_heap_allocator;
}

/* Before we unmap it: liballocs does not see our munmaps. */
static void unregister_mapping(void *start)
{
	if (!live) return;
	not_stopped();
	struct big_allocation *b = __lookup_bigalloc_from_root(start, &__mmap_allocator, NULL);
	if (b && b->begin == start && b->suballocator == &__alaska_heap_allocator)
		__liballocs_delete_bigalloc_at(start, &__mmap_allocator);
}

void alaska_liballocs_register_heap(void *start, unsigned long size)
{
	if (live) register_mapping(start, size);
}

void alaska_liballocs_unregister_heap(void *start)
{
	unregister_mapping(start);
}

void alaska_liballocs_register_huge(void *base, unsigned long mapping_size)
{
	if (live) register_mapping(base, mapping_size);
}

void alaska_liballocs_unregister_huge(void *base)
{
	unregister_mapping(base);
}

/* Allocation site -> uniqtype, so only a site's first allocation asks liballocs (which
 * takes its lock). Open addressing; an entry is claimed by moving its site from NULL to
 * BUSY and published by a release store of the site after the rest. A site may be
 * entered twice by racing misses, which is harmless. */
#define SITE_CACHE_SIZE 4096
#define SITE_BUSY ((const void *) 1)
struct site_entry
{
	const void *site;
	struct uniqtype *t;     /* NULL: liballocs knows no type for the site */
	allocsite_id_t id;      /* -1: none */
};
static struct site_entry site_cache[SITE_CACHE_SIZE];

static unsigned site_hash(const void *site)
{
	uintptr_t x = (uintptr_t) site;
	x ^= x >> 17;
	x *= 0x9E3779B97F4A7C15ull;
	return (unsigned) (x >> 52) & (SITE_CACHE_SIZE - 1);
}

static void site_resolve(const void *site, struct site_entry *out)
{
	unsigned h = site_hash(site);
	for (unsigned i = 0; i < SITE_CACHE_SIZE; ++i)
	{
		struct site_entry *e = &site_cache[(h + i) & (SITE_CACHE_SIZE - 1)];
		const void *s = __atomic_load_n(&e->site, __ATOMIC_ACQUIRE);
		if (s == site) { *out = *e; return; }
		if (!s) break;
	}

	not_stopped();
	struct allocsite_entry *found = __liballocs_find_allocsite_entry_at(site);
	*out = (struct site_entry) {
		.site = site,
		.t = found ? found->uniqtype : NULL,
		.id = found ? __liballocs_allocsite_id(site) : (allocsite_id_t) -1
	};
	for (unsigned i = 0; i < SITE_CACHE_SIZE; ++i)
	{
		struct site_entry *e = &site_cache[(h + i) & (SITE_CACHE_SIZE - 1)];
		const void *s = NULL;
		if (__atomic_compare_exchange_n(&e->site, &s, SITE_BUSY, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
		{
			e->t = out->t;
			e->id = out->id;
			__atomic_store_n(&e->site, site, __ATOMIC_RELEASE);
			return;
		}
		if (s == site) return;
	}
	static int said;
	if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
	{
		static const char msg[] = "alaska: liballocs allocation-site cache full (4096 sites): "
			"allocations from other sites ask liballocs, under its lock, every time. "
			"Fix: raise SITE_CACHE_SIZE in rt/liballocs_allocator.c\n";
		(void)!write(STDERR_FILENO, msg, sizeof msg - 1);
	}
}

static struct insert *trailer(void *base)
{
	return insert_for_chunk(base, alaska_object_size);
}

void alaska_liballocs_type_object(void *backing_base, int is_realloc)
{
	/* Nowhere to put a trailer (not ours, or a malloc-backed huge object): skip it, as
	 * liballocs' lifetime hooks do. */
	if (!live || !backing_base || alaska_object_size(backing_base) < sizeof (struct insert)) return;
	not_stopped();
	const void *site = __current_allocsite;
	struct insert *ins = trailer(backing_base);
	/* liballocs set the lifetime policies (__liballocs_notify_alaska_alloc); keep them. */
	unsigned char policies = ins->common.lifetime_policies;
	if (site)
	{
		struct site_entry e;
		site_resolve(site, &e);
		if (!e.t && is_realloc) return;
		*ins = (struct insert) { .with_type = {
			.always_1 = 1,
			.alloc_site_id = e.id,
			.uniqtype_shifted = UNIQTYPE_SHIFT_FOR_INSERT(e.t),
			.lifetime_policies = policies
		} };
	}
	else if (!is_realloc)
		*ins = (struct insert) { .initial = { .lifetime_policies = policies } };
}

/* Called by liballocs, maybe with the world stopped (stackscan's queries): takes no
 * lock a stopped thread could hold. */
static liballocs_err_t get_info(void *obj, struct big_allocation *maybe_bigalloc,
	struct uniqtype **out_type, void **out_base,
	unsigned long *out_size, const void **out_site)
{
	void *base = alaska_object_base(obj);
	if (!base) return &__liballocs_err_unindexed_heap_object;
	if (out_base) *out_base = base;
	if (out_size) *out_size = alaska_object_requested_size(base);
	if (out_site) *out_site = NULL;
	if (out_type)
	{
		struct insert *ins = trailer(base);
		*out_type = ins->with_type.always_1
			? UNIQTYPE_UNSHIFT_FROM_INSERT(ins->with_type.uniqtype_shifted) : NULL;
		if (!*out_type) return &__liballocs_err_unrecognised_alloc_site;
	}
	return NULL;
}

/* liballocs finds an object's trailer through this, alaska through alaska_object_size:
 * they must agree. NOTE: inside dlopen, before liballocs is told of the load, liballocs
 * does not yet know this allocator, so it treats our objects as having no lifetime
 * insert. */
static unsigned long get_size(void *obj)
{
	return alaska_object_size(obj);
}

static void lifetime_free(struct allocated_chunk *start)
{
	if (&__liballocs_alaska_lifetime_free) __liballocs_alaska_lifetime_free(start);
}

__attribute__((visibility("default"))) struct allocator __alaska_heap_allocator = {
	.name = "alaska",
	.min_alignment = 16,
	/* Compaction moves objects: nothing about one stays true to cache. */
	.is_cacheable = 0,
	.get_info = get_info,
	.get_size = get_size,
	.free = lifetime_free
};
