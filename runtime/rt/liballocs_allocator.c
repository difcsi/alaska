/*
 * This file is part of the Alaska Handle-Based Memory Management System
 *
 * liballocs integration: libalaska's own liballocs allocator.
 *
 * Defines __alaska_heap_allocator, registers alaska's heap (one bigalloc) and its
 * huge objects with liballocs. An allocation writes only its site in the object's
 * trailing `struct insert`, as liballocs' own malloc does; the first query for its type
 * looks the site up, and leaves the type there (type_of). Queries read base and size
 * from alaska's page table: no side table.
 *
 * The trailer also says who holds the object: a bit per lifetime policy. Bit 0,
 * liballocs' manual policy, is the owner's hold: with lifetime policies, on every object
 * from its allocation, it stands for the program and alaska's collector. Others (a language runtime's) come
 * and go through liballocs' API. An object is freed once nobody holds it: by us when
 * we let go last (alaska_liballocs_let_go, and the collector after alaska_liballocs_held),
 * by liballocs, through our `free`, when another does.
 *
 * Built only with ALASKA_ENABLE_LIBALLOCS, against liballocs' headers. Every
 * liballocs symbol is referenced weakly, so with liballocs not loaded none of this
 * runs. Nothing here may call liballocs while the barrier has the world stopped.
 */

#define _GNU_SOURCE
#include <stdint.h>
#include <unistd.h>
#include <liballocs.h>
#include <pageindex.h>
#include <malloc-meta.h>
#include <alaska/liballocs_allocator.h>

#pragma weak __liballocs_global_init
#pragma weak __liballocs_new_bigalloc
#pragma weak __liballocs_delete_bigalloc_at
#pragma weak __lookup_bigalloc_from_root
#pragma weak __liballocs_find_allocsite_entry_at
#pragma weak __liballocs_allocsite_id
#pragma weak __liballocs_register_gc_policy
#pragma weak __mmap_allocator
#pragma weak __liballocs_notify_unknown_static_address
#pragma weak __liballocs_register_file_unload_callback
#pragma weak __liballocs_allocsite_file_is_known
#pragma weak __static_file_allocator
#pragma weak __liballocs_err_unindexed_heap_object
#pragma weak __liballocs_err_unrecognised_alloc_site

/* rt/liballocs_export.cpp */
extern void *alaska_object_base(void *backing);
extern unsigned long alaska_object_size(void *backing);
extern unsigned long alaska_object_requested_size(void *backing);
extern int alaska_stopped_the_world(void);
extern void *alaska_handle_for(void *backing);
/* rt/halloc.cpp */
extern void alaska_hfree_now(void *ptr);
/* rt/liballocs_halloc.cpp */
extern int alaska_leave_to_collector(void *ptr);
/* liballocs', newer than the rest */
extern _Bool __liballocs_register_file_unload_callback(void (*fn)(const void *begin, const void *end));
extern _Bool __liballocs_allocsite_file_is_known(const void *allocsite);

/* As Heap.hpp. The heap is one bigalloc; liballocs' are at most BIGGEST_SANE_BIGALLOC
 * (the configure step checks this too). */
#ifndef HEAP_SIZE_SHIFT_FACTOR
#define HEAP_SIZE_SHIFT_FACTOR 33
#endif
_Static_assert(HEAP_SIZE_SHIFT_FACTOR <= 39 && (1ull << HEAP_SIZE_SHIFT_FACTOR) <= BIGGEST_SANE_BIGALLOC,
	"alaska's heap must fit in one liballocs bigalloc: HEAP_SIZE_SHIFT_FACTOR at most 39");
_Static_assert(ALASKA_LIBALLOCS_INSERT_RESERVE >= sizeof (struct insert),
	"each object's trailer holds a struct insert");

extern struct allocator __alaska_heap_allocator;

/* liballocs is loaded and initialised: set once, by alaska_liballocs_init. */
static _Bool live;

/* This liballocs has lifetime policies. */
static _Bool lifetimes;

/* Below: told by liballocs that a file is unloaded. */
static _Bool told_of_unloads;
static void file_unloaded(const void *begin, const void *end);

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

void alaska_liballocs_init(void)
{
	if (live) return;
	if (!&__liballocs_global_init) return;
	/* With libalaska a DT_NEEDED of the program our constructor runs before liballocs'
	 * own; its init is safe to call early, and only once. */
	if (!__liballocs_is_initialized) __liballocs_global_init();
	/* Not with liballocs_dummyweaks.so alone, which never initialises. */
	if (!&__liballocs_is_initialized || !__liballocs_is_initialized) return;
#ifdef LIFETIME_POLICIES
	if (&__liballocs_register_gc_policy) lifetimes = 1;
#endif
	told_of_unloads = &__liballocs_register_file_unload_callback
		&& __liballocs_register_file_unload_callback(file_unloaded);
	if (!told_of_unloads)
	{
		static const char msg[] = "alaska: this liballocs does not say when a library is unloaded, so "
			"each allocation asks it for its type at once, under its lock, which is slow. "
			"Fix: use the liballocs that contrib/liballocs pins\n";
		(void)!write(STDERR_FILENO, msg, sizeof msg - 1);
	}
	live = 1;
}

/* A mapping of ours as a bigalloc of alaska's, which alaska's allocator also
 * suballocates, under the mmap allocator's bigalloc for it: liballocs indexes our
 * mappings like anyone's, and may have merged this one with its neighbours, so that
 * bigalloc can be bigger. The bigalloc is published before we can set its suballocator
 * (new_bigalloc takes none): a query in between finds no object, and none can come
 * before we hand out the mapping's objects anyway. */
static void register_mapping(void *start, unsigned long size)
{
	not_stopped();
	struct big_allocation *parent = __lookup_bigalloc_from_root(start, &__mmap_allocator, NULL);
	if (!parent || (char *) parent->end < (char *) start + size)
	{
		static const char msg[] = "alaska: liballocs has no mapping covering a mapping of ours "
			"(it did not see the mmap): queries on its objects will find nothing\n";
		(void)!write(STDERR_FILENO, msg, sizeof msg - 1);
		return;
	}
	struct big_allocation *b = __liballocs_new_bigalloc(start, size, NULL, NULL, parent,
		&__alaska_heap_allocator);
	if (!b)
	{
		static const char msg[] = "alaska: liballocs refused a bigalloc for a mapping of ours; "
			"queries on its objects will find nothing\n";
		(void)!write(STDERR_FILENO, msg, sizeof msg - 1);
		return;
	}
	b->suballocator = &__alaska_heap_allocator;
}

/* Before we unmap it: liballocs then drops the mapping, which must not hold ours. */
static void unregister_mapping(void *start)
{
	if (!live) return;
	not_stopped();
	struct big_allocation *b = __lookup_bigalloc_from_root(start, &__alaska_heap_allocator, NULL);
	if (b && b->begin == start)
		__liballocs_delete_bigalloc_at(start, &__alaska_heap_allocator);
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

/* An object's site is looked up when its type is first asked for. By then the file the site was
 * in may be unloaded, and another's code be at its address. So a trailer has the number of files
 * unloaded before its object was allocated, and we keep where each was: the site is still what it
 * was if none unloaded since covers it. */
#define MAX_UNLOADS ((1u << 12) - 1) /* what the spare bits of a struct insert_initial hold */
static struct { const void *begin, *end; } unloaded[MAX_UNLOADS];
static unsigned unloads;
/* More were unloaded than that: a site not looked up yet cannot be trusted. */
static _Bool unloads_lost;
static _Bool unloaded_since(const void *site, unsigned since)
{
	if (__atomic_load_n(&unloads_lost, __ATOMIC_ACQUIRE)) return 1;
	unsigned n = __atomic_load_n(&unloads, __ATOMIC_ACQUIRE);
	for (unsigned i = since; i < n; ++i)
		if (site >= unloaded[i].begin && site < unloaded[i].end) return 1;
	return 0;
}

/* Must an allocation's site be looked up at once? */
static _Bool eager(void)
{
	if (!told_of_unloads) return 1;
	if (__atomic_load_n(&unloads, __ATOMIC_RELAXED) < MAX_UNLOADS) return 0;
	static int said;
	if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
	{
		static const char msg[] = "alaska: 4095 libraries unloaded, as many as an object's trailer can "
			"count: from now on each allocation looks its type up at once, which is slower. "
			"Fix: keep libraries loaded instead of loading them again and again\n";
		(void)!write(STDERR_FILENO, msg, sizeof msg - 1);
	}
	return 1;
}

/* Allocation site -> uniqtype, so that only the first lookup of a site asks liballocs (which
 * takes its lock). Open addressing; an entry is claimed by moving its site from NULL to
 * BUSY and published by a release store of the site after the rest. A site may be
 * entered twice by racing misses, which is harmless. A file's unload drops its sites. One may
 * be entered just after, so an entry too has the number of files unloaded before its lookup,
 * written last and read first: with that of a new entry come the rest of it. No lock: the
 * barrier may stop a thread anywhere here, and unloads come with liballocs' lock held. */
#define SITE_CACHE_SIZE 4096
#define SITE_BUSY ((const void *) 1)
struct site_entry
{
	const void *site;
	struct uniqtype *t;     /* NULL: liballocs knows no type for the site */
	allocsite_id_t id;      /* -1: none */
	unsigned since;
};
static struct site_entry site_cache[SITE_CACHE_SIZE];

static unsigned site_hash(const void *site)
{
	uintptr_t x = (uintptr_t) site;
	x ^= x >> 17;
	x *= 0x9E3779B97F4A7C15ull;
	return (unsigned) (x >> 52) & (SITE_CACHE_SIZE - 1);
}

/* Called by liballocs, with its lock held, so never twice at once, and before the addresses can
 * be another file's. It may call nothing. */
static void file_unloaded(const void *begin, const void *end)
{
	if (unloads == MAX_UNLOADS) __atomic_store_n(&unloads_lost, 1, __ATOMIC_RELEASE);
	else
	{
		unloaded[unloads].begin = begin;
		unloaded[unloads].end = end;
		__atomic_store_n(&unloads, unloads + 1, __ATOMIC_RELEASE);
	}
	for (unsigned i = 0; i < SITE_CACHE_SIZE; ++i)
	{
		const void *s = __atomic_load_n(&site_cache[i].site, __ATOMIC_RELAXED);
		if (s >= begin && s < end) __atomic_store_n(&site_cache[i].site, NULL, __ATOMIC_RELEASE);
	}
}

/* Does liballocs have the allocation sites of the file `site` is in? */
static _Bool file_known(const void *site)
{
	return &__liballocs_allocsite_file_is_known ? __liballocs_allocsite_file_is_known(site)
		: __lookup_bigalloc_from_root(site, &__static_file_allocator, NULL) != NULL;
}

/* A constructor's few are normal; so many are not. */
static void site_unknown(void)
{
	static unsigned n;
	if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) != 100000) return;
	static const char msg[] = "alaska: 100000 type lookups for allocations from code in no file "
		"liballocs knows: they find no type, and each asks liballocs, under its lock. "
		"Fix: load the library with dlopen, not dlmopen\n";
	(void)!write(STDERR_FILENO, msg, sizeof msg - 1);
}

static void site_cache_enter(const struct site_entry *new)
{
	unsigned h = site_hash(new->site);
	for (unsigned i = 0; i < SITE_CACHE_SIZE; ++i)
	{
		struct site_entry *e = &site_cache[(h + i) & (SITE_CACHE_SIZE - 1)];
		const void *s = NULL;
		if (!__atomic_compare_exchange_n(&e->site, &s, SITE_BUSY, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) continue;
		__atomic_store_n(&e->t, new->t, __ATOMIC_RELAXED);
		__atomic_store_n(&e->id, new->id, __ATOMIC_RELAXED);
		__atomic_store_n(&e->since, new->since, __ATOMIC_RELEASE);
		__atomic_store_n(&e->site, new->site, __ATOMIC_RELEASE);
		return;
	}
	static int said;
	if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
	{
		static const char msg[] = "alaska: liballocs allocation-site cache full (4096 sites): "
			"lookups of other sites ask liballocs, under its lock, every time. "
			"Fix: raise SITE_CACHE_SIZE in rt/liballocs_allocator.c\n";
		(void)!write(STDERR_FILENO, msg, sizeof msg - 1);
	}
}

/* What `site` allocates, for an object allocated when `since` files had been unloaded. Whether
 * that is for good: not while liballocs has yet to be told of the site's file, nor, if the site
 * is not in the cache, with the world stopped. */
static _Bool site_resolve(const void *site, unsigned since, struct site_entry *out)
{
	const struct site_entry unknown = { .site = site, .t = NULL, .id = (allocsite_id_t) -1 };
	*out = unknown;
	if (unloaded_since(site, since)) return 1;
	unsigned h = site_hash(site);
	for (unsigned i = 0; told_of_unloads && i < SITE_CACHE_SIZE; ++i)
	{
		struct site_entry *e = &site_cache[(h + i) & (SITE_CACHE_SIZE - 1)];
		const void *s = __atomic_load_n(&e->site, __ATOMIC_ACQUIRE);
		if (!s) break;
		if (s != site || unloaded_since(site, __atomic_load_n(&e->since, __ATOMIC_ACQUIRE))) continue;
		out->t = __atomic_load_n(&e->t, __ATOMIC_RELAXED);
		out->id = __atomic_load_n(&e->id, __ATOMIC_RELAXED);
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (__atomic_load_n(&e->site, __ATOMIC_RELAXED) == site) goto found;
	}

	*out = unknown;
	if (alaska_stopped_the_world()) return 0;
	out->since = __atomic_load_n(&unloads, __ATOMIC_ACQUIRE);
	struct allocsite_entry *entry = __liballocs_find_allocsite_entry_at(site);
	if (!entry)
	{
		/* A dlopened library's constructors run before liballocs is told of it, unless we ask. */
		if (&__liballocs_notify_unknown_static_address) __liballocs_notify_unknown_static_address(site);
		if (!file_known(site)) { site_unknown(); return 0; }
		entry = __liballocs_find_allocsite_entry_at(site);
	}
	if (entry)
	{
		out->t = entry->uniqtype;
		out->id = __liballocs_allocsite_id(site);
	}
	if (told_of_unloads) site_cache_enter(out);
found:
	/* Its file may have gone while we looked, and what we found be another's. */
	if (unloaded_since(site, since)) *out = unknown;
	return 1;
}

static struct insert *trailer(void *base)
{
	return insert_for_chunk(base, alaska_object_size);
}

/* Not if it isn't ours, or is a malloc-backed huge object. */
static _Bool has_trailer(void *base)
{
	return base && alaska_object_size(base) >= sizeof (struct insert);
}

/* The trailer, or NULL if there is none: one lookup of the size. */
static struct insert *trailer_at(void *base)
{
	unsigned long size = base ? alaska_object_size(base) : 0;
	return size < sizeof (struct insert) ? NULL : insert_for_chunk_and_caller_usable_size(base,
		caller_usable_size_for_chunk_and_usable_size(base, size));
}

/* `now` but for its policies, which stay as they are: another thread may attach or detach one. */
static void store_keeping_policies(struct insert *ins, struct insert now)
{
	unsigned long *word = (unsigned long *) ins, old = __atomic_load_n(word, __ATOMIC_RELAXED), new;
	do
	{
		struct insert was;
		__builtin_memcpy(&was, &old, sizeof was);
		now.common.lifetime_policies = was.common.lifetime_policies;
		__builtin_memcpy(&new, &now, sizeof new);
	} while (!__atomic_compare_exchange_n(word, &old, new, 1, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
}

/* The type in a trailer, looked up now if it has not been. The object may move or be let go of
 * meanwhile: the exchange only ever replaces a site by what that site allocates. */
static struct uniqtype *type_of(struct insert *ins)
{
	unsigned long *word = (unsigned long *) ins, old = __atomic_load_n(word, __ATOMIC_ACQUIRE);
	while (1)
	{
		struct insert was;
		__builtin_memcpy(&was, &old, sizeof was);
		if (was.with_type.always_1) return UNIQTYPE_UNSHIFT_FROM_INSERT(was.with_type.uniqtype_shifted);
		const void *site = (const void *)(uintptr_t) was.initial.alloc_site;
		struct site_entry e;
		if (!site || !site_resolve(site, was.initial.unused, &e)) return NULL;
		struct insert now = { .with_type = {
			.always_1 = 1,
			.alloc_site_id = e.id,
			.uniqtype_shifted = UNIQTYPE_SHIFT_FOR_INSERT(e.t),
			.lifetime_policies = was.common.lifetime_policies
		} };
		unsigned long new;
		__builtin_memcpy(&new, &now, sizeof new);
		if (__atomic_compare_exchange_n(word, &old, new, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return e.t;
	}
}

static struct insert initial_insert(void)
{
	return (struct insert) { .initial = {
		.alloc_site = (uintptr_t) __current_allocsite,
		.unused = __atomic_load_n(&unloads, __ATOMIC_RELAXED),
		.lifetime_policies = lifetimes ? MANUAL_DEALLOCATION_FLAG : 0
	} };
}

void alaska_liballocs_type_new(void *backing_base, unsigned long size)
{
	if (!live) return;
	struct insert *ins = insert_for_chunk_and_caller_usable_size(backing_base,
		caller_usable_size_for_chunk_and_usable_size(backing_base, size));
	*ins = initial_insert();
	if (__builtin_expect(eager(), 0)) (void) type_of(ins);
}

void alaska_liballocs_type_object(void *backing_base, int is_realloc)
{
	struct insert *ins = live ? trailer_at(backing_base) : NULL;
	if (!ins) return;
	/* A new object's slot may be recycled: its former occupant's policies are gone. */
	struct insert now = initial_insert();
	if (is_realloc) store_keeping_policies(ins, now);
	else *ins = now;
	if (__builtin_expect(eager(), 0)) (void) type_of(ins);
}

/* Called by liballocs, maybe with the world stopped (stackscan's queries): then it takes no
 * lock, and a type not looked up yet may be missing. */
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
		*out_type = type_of(trailer(base));
		if (!*out_type) return &__liballocs_err_unrecognised_alloc_site;
	}
	return NULL;
}

/* Called by liballocs, maybe with the world stopped: calls nothing of liballocs', and takes only
 * the huge allocator's lock, which no stopped thread holds, as get_info does. The object keeps its
 * site; who holds it may change meanwhile, and keeps that. */
static liballocs_err_t set_type(struct big_allocation *maybe_the_allocation, void *obj,
	struct uniqtype *new_t)
{
	void *base = alaska_object_base(obj);
	if (!has_trailer(base)) return &__liballocs_err_unindexed_heap_object;
	unsigned long *word = (unsigned long *) trailer(base), old = __atomic_load_n(word, __ATOMIC_RELAXED);
	while (1)
	{
		struct insert was;
		__builtin_memcpy(&was, &old, sizeof was);
		struct insert now = { .with_type = {
			.always_1 = 1,
			.alloc_site_id = was.with_type.always_1 ? was.with_type.alloc_site_id : (allocsite_id_t) -1,
			.uniqtype_shifted = UNIQTYPE_SHIFT_FOR_INSERT(new_t),
			.lifetime_policies = was.common.lifetime_policies
		} };
		unsigned long new;
		__builtin_memcpy(&new, &now, sizeof new);
		if (__atomic_compare_exchange_n(word, &old, new, 1, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return NULL;
	}
}

/* liballocs finds an object's trailer through this, alaska through alaska_object_size:
 * they must agree. */
static unsigned long get_size(void *obj)
{
	return alaska_object_size(obj);
}

int alaska_liballocs_lifetimes(void)
{
	return lifetimes;
}

/* These policies, as they are in a trailer's word. */
static unsigned long in_trailer(unsigned char policies)
{
	struct insert ins = { .common = { .lifetime_policies = policies } };
	unsigned long word;
	__builtin_memcpy(&word, &ins, sizeof word);
	return word;
}

int alaska_liballocs_let_go(void *backing_base, int referenced)
{
	struct insert *ins = trailer_at(backing_base);
	if (!ins) return 1;
	/* The collector's, and the hold stays for it. */
	if (referenced) return 0;
	unsigned long manual = in_trailer(MANUAL_DEALLOCATION_FLAG);
	unsigned long old = __atomic_fetch_and((unsigned long *) ins, ~manual,
		__ATOMIC_ACQ_REL);
	/* Without the hold it was let go of before, and its last holder frees it. */
	return (old & in_trailer(0xf)) == manual;
}

int alaska_liballocs_held(void *backing_base)
{
	struct insert *ins = lifetimes ? trailer_at(backing_base) : NULL;
	return ins && ins->common.lifetime_policies != MANUAL_DEALLOCATION_FLAG;
}

void alaska_liballocs_copy_type(void *new_base, void *old_base)
{
	if (!has_trailer(new_base) || !has_trailer(old_base)) return;
	struct insert ins = *trailer(old_base);
	ins.common.lifetime_policies = MANUAL_DEALLOCATION_FLAG;
	*trailer(new_base) = ins;
}

/* Called by liballocs when an object's last policy was detached: we let go of it before. */
static void free_unheld(struct allocated_chunk *start)
{
	void *handle = alaska_handle_for(start);
	if (handle && alaska_leave_to_collector(handle))
	{
		/* Stored again since. */
		__atomic_fetch_or((unsigned long *) trailer(start), in_trailer(MANUAL_DEALLOCATION_FLAG),
			__ATOMIC_ACQ_REL);
		return;
	}
	alaska_hfree_now(handle ? handle : start);
}

__attribute__((visibility("default"))) struct allocator __alaska_heap_allocator = {
	.name = "alaska",
	.min_alignment = 16,
	/* Compaction moves objects: nothing about one stays true to cache. */
	.is_cacheable = 0,
	.has_lifetime_insert = 1,
	.get_info = get_info,
	.set_type = set_type,
	.get_size = get_size,
	.free = free_unheld
};
