/*
 * This file is part of the Alaska Handle-Based Memory Management System
 *
 * The typed free (ALASKA_REFCOUNT_FREE=typed): the pointer bitmap of a uniqtype, one
 * bit per 8-byte word of the element.
 *
 * A type is flattened into two bitmaps: the words anything covers, and the words
 * something covering them does not mark. A word is marked when it is covered and every
 * member covering it marks it: an ADDRESS of 8 bytes at an 8-aligned offset. So a union
 * word is marked only if all its members covering it mark it, members that do not cover
 * it do not vote, and a pointer at an offset not a multiple of 8 is not marked. A
 * composite's padding covers its words too, unmarked.
 *
 * The top-level struct's trailing member, if an unbounded array or a T tail[0], is
 * the flexible tail. What cannot be read is untyped (-1), never a guessed map: an
 * unknown kind or a SUBPROGRAM (code, not data), a cycle or nesting past MAX_DEPTH, a
 * work budget spent, an element over MAX_BYTES or of no bytes, an unbounded array
 * anywhere but as that tail, an unbounded composite without one, a member at an
 * absolute address (a frame's), __uninterpreted_byte (allocscc could not tell). Untyped
 * leaks the object's children; a wrong map frees a live one.
 *
 * Nor is a guess of allocscc's taken for a type. T is an array only as T[]: it gives
 * offsetof (T, m) + n plain T. And a size that adds sizeofs is a struct of them as they
 * are written, not as they lie: read only if that is known, or marks nothing.
 */

#include <stdint.h>
#include <string.h>
#include <limits.h>
#include <uniqtype-defs.h>
#include <alaska/liballoc.h>
#include <alaska/typed_layout.h>

/* An element's bitmap over this is 256 KiB: such a type is untyped. */
#define MAX_BYTES (16ul << 20)
#define MAX_DEPTH 64

struct flat {
	uint64_t *covered, *unmarked, *whole;
	unsigned long bytes;  /* the element's; nothing past it is recorded */
	unsigned long budget; /* nodes left to visit: bounds a malformed type's fan-out */
	const struct uniqtype *path[MAX_DEPTH + 1]; /* the composites and arrays we are in */
};

static int unbounded_array(const struct uniqtype *t)
{
	return UNIQTYPE_IS_ARRAY_TYPE(t) &&
		(t->un.array.nelems == UNIQTYPE_ARRAY_LENGTH_UNBOUNDED || t->pos_maxoff == UINT_MAX);
}

static void set_words(uint64_t *map, unsigned long from, unsigned long to)
{
	for (unsigned long w = from / 8; w < (to + 7) / 8; w++)
		map[w / 64] |= 1ul << (w % 64);
}

/* Bytes [off, off + size) hold no pointer. */
static void plain(struct flat *f, unsigned long off, unsigned long size)
{
	if (off >= f->bytes || size == 0) return;
	unsigned long end = size > f->bytes - off ? f->bytes : off + size;
	set_words(f->covered, off, end);
	set_words(f->unmarked, off, end);
}

static int flatten(struct flat *f, const struct uniqtype *t, unsigned long off, int depth);

/* A composite's words that no one member wholly holds (padding, or bytes split between
 * members) hold no pointer: in a union, such an arm then votes against the word, as a
 * copy of the arm copies its padding too. */
static void padding(struct flat *f, const struct uniqtype *t, unsigned long off,
	unsigned long size, int skip)
{
	unsigned long end = size > f->bytes - off ? f->bytes : off + size;
	for (unsigned long w = off / 8; w < (end + 7) / 8; w++)
		f->whole[w / 64] &= ~(1ul << (w % 64));
	for (unsigned i = 0; i < t->un.composite.nmemb; i++) {
		if ((int) i == skip) continue;
		const struct uniqtype_rel_info *m = &t->related[i];
		if (!m->un.memb.ptr || m->un.memb.ptr->pos_maxoff == UINT_MAX) continue;
		unsigned long from = off + m->un.memb.off, to = from + m->un.memb.ptr->pos_maxoff;
		if (to > end) to = end;
		for (unsigned long w = (from + 7) / 8; w < to / 8; w++)
			f->whole[w / 64] |= 1ul << (w % 64);
	}
	for (unsigned long w = off / 8; w < (end + 7) / 8; w++)
		if (!(f->whole[w / 64] & (1ul << (w % 64)))) {
			f->covered[w / 64] |= 1ul << (w % 64);
			f->unmarked[w / 64] |= 1ul << (w % 64);
		}
}

static int flatten_members(struct flat *f, const struct uniqtype *t, unsigned long off,
	int depth, int skip)
{
	for (unsigned i = 0; i < t->un.composite.nmemb; i++) {
		if ((int) i == skip) continue;
		const struct uniqtype_rel_info *m = &t->related[i];
		if (m->un.memb.is_absolute_address) return -1;
		if (flatten(f, m->un.memb.ptr, off + m->un.memb.off, depth + 1)) return -1;
	}
	return 0;
}

static int flatten(struct flat *f, const struct uniqtype *t, unsigned long off, int depth)
{
	if (!t || depth > MAX_DEPTH || f->budget-- == 0) return -1;
	f->path[depth] = t;
	for (int d = 0; d < depth; d++)
		if (f->path[d] == t) return -1;
	unsigned long size = t->pos_maxoff;
	if (size == UINT_MAX || unbounded_array(t)) return -1;
	if (off >= f->bytes) return 0;

	switch (UNIQTYPE_KIND(t)) {
	case ADDRESS:
		if (size == 0) return -1;
		if (size == 8 && !(off & 7) && off + 8 <= f->bytes)
			f->covered[off / 64 / 8] |= 1ul << (off / 8 % 64);
		else
			plain(f, off, size);
		return 0;
	case BASE:
	case ENUMERATION:
	case SUBRANGE:
	case VOID:
		plain(f, off, size);
		return 0;
	case COMPOSITE:
		padding(f, t, off, size, -1);
		return flatten_members(f, t, off, depth, -1);
	case ARRAY: {
		const struct uniqtype *e = t->related[0].un.t.ptr;
		if (!e || e->pos_maxoff == UINT_MAX) return -1;
		unsigned long n = t->un.array.nelems, esz = e->pos_maxoff;
		if (n == 0 || esz == 0) return 0;
		switch (UNIQTYPE_KIND(e)) {
		case BASE: case ENUMERATION: case SUBRANGE: case VOID:
			plain(f, off, n * esz);
			return 0;
		}
		for (unsigned long i = 0; i < n && off + i * esz < f->bytes; i++)
			if (flatten(f, e, off + i * esz, depth + 1)) return -1;
		return 0;
	}
	default:
		return -1;
	}
}

/* The map of `bytes` of t (less its member `skip`) into *map, inline or allocated, and
 * whether it marks anything into *has. */
static int build_map(const struct uniqtype *t, unsigned long bytes, int skip,
	uint64_t *inline_word, const uint64_t **map, uint8_t *has)
{
	unsigned long words = (bytes + 511) / 512;
	uint64_t inline_unmarked = 0, inline_whole = 0;
	uint64_t *covered = inline_word, *unmarked = &inline_unmarked, *whole = &inline_whole;
	*inline_word = 0;
	if (words > 1) {
		covered = alaska_internal_calloc(3 * words, sizeof(uint64_t));
		if (!covered) return -1;
		unmarked = covered + words;
		whole = unmarked + words;
	}
	struct flat f = { covered, unmarked, whole, bytes, 4096 + 16 * bytes, { t } };
	int r = 0;
	if (skip >= 0) {
		padding(&f, t, 0, bytes, skip);
		r = flatten_members(&f, t, 0, 0, skip);
	} else
		r = flatten(&f, t, 0, 0);
	*has = 0;
	for (unsigned long i = 0; i < words; i++)
		if ((covered[i] &= ~unmarked[i])) *has = 1;
	if (r) {
		if (covered != inline_word) alaska_internal_free(covered);
		return -1;
	}
	/* The scratch stays allocated with the map: freed never, like the map. */
	*map = covered;
	return 0;
}

static int untyped(struct alaska_type_layout *out)
{
	if (out->elem_map && out->elem_map != &out->elem_inline && out->elem_map != out->tail_map)
		alaska_internal_free((void *) out->elem_map);
	if (out->tail_map && out->tail_map != &out->tail_inline)
		alaska_internal_free((void *) out->tail_map);
	memset(out, 0, sizeof *out);
	return -1;
}

/* `more`: t's trailing array is of these and goes on past t, whatever its bound; untyped if
 * it has no such array. */
static int build_layout(const struct uniqtype *t, const struct uniqtype *more,
	struct alaska_type_layout *out)
{
	memset(out, 0, sizeof *out);
	/* malloc(n * sizeof (T)) as T[]: the element is T. */
	if (t && unbounded_array(t)) {
		t = t->related[0].un.t.ptr;
		out->is_array = 1;
	}
	if (!t || unbounded_array(t)) return untyped(out);
	if (UNIQTYPE_KIND(t) == BASE && t->un.base.enc == 0) return untyped(out);

	/* A flexible trailing array: the member at the greatest offset, unbounded or of no
	 * elements (GNU T tail[0]); a struct's, not a union's, whose arms all start at 0. */
	int tail = -1;
	unsigned long fixed = t->pos_maxoff;
	const struct uniqtype *te = NULL;
	if (UNIQTYPE_KIND(t) == COMPOSITE && t->un.composite.nmemb > 0 && !t->un.composite.not_simultaneous) {
		unsigned last = 0;
		for (unsigned i = 1; i < t->un.composite.nmemb; i++)
			if (t->related[i].un.memb.off >= t->related[last].un.memb.off) last = i;
		const struct uniqtype *m = t->related[last].un.memb.ptr;
		if (m && (unbounded_array(m) || (UNIQTYPE_IS_ARRAY_TYPE(m) &&
				(m->un.array.nelems == 0 || (more && m->related[0].un.t.ptr == more))))) {
			tail = last;
			fixed = t->related[last].un.memb.off;
			te = m->related[0].un.t.ptr;
			if (!te || unbounded_array(te) || te->pos_maxoff == UINT_MAX) return untyped(out);
			if (te->pos_maxoff == 0 || te->pos_maxoff > MAX_BYTES) return untyped(out);
		}
	}
	if (more && te != more) return untyped(out);
	/* An array of these is not C: which of them the tail follows is unknown. */
	if (te && out->is_array) return untyped(out);
	if (fixed == UINT_MAX || fixed > MAX_BYTES) return untyped(out);

	if (te) {
		if (build_map(te, te->pos_maxoff, -1, &out->tail_inline, &out->tail_map, &out->tail_has_pointers))
			return untyped(out);
		out->tail_elem_bytes = te->pos_maxoff;
		/* No fixed part: the first element is the tail's. */
		if (fixed == 0) {
			out->elem_inline = out->tail_inline;
			out->elem_map = out->tail_map == &out->tail_inline ? &out->elem_inline : out->tail_map;
			out->elem_bytes = out->tail_elem_bytes;
			out->elem_has_pointers = out->tail_has_pointers;
			out->is_array = 1;
			return 0;
		}
	}
	if (fixed == 0 || build_map(t, fixed, tail, &out->elem_inline, &out->elem_map, &out->elem_has_pointers))
		return untyped(out);
	out->elem_bytes = fixed;
	return 0;
}

int alaska_type_layout_build(const struct uniqtype *t, int is_sum, struct alaska_type_layout *out)
{
	if (!is_sum) return build_layout(t, NULL, out);
	/* sizeof (T) + n * sizeof (U) with T ending in a U[]: T says where they lie. */
	if (t && UNIQTYPE_KIND(t) == COMPOSITE && t->un.composite.nmemb == 2) {
		const struct uniqtype *rest = t->related[1].un.memb.ptr;
		if (rest && unbounded_array(rest) && rest->related[0].un.t.ptr &&
			build_layout(t->related[0].un.memb.ptr, rest->related[0].un.t.ptr, out) == 0) return 0;
	}
	if (build_layout(t, NULL, out)) return -1;
	return out->elem_has_pointers || out->tail_has_pointers ? untyped(out) : 0;
}
