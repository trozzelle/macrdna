/*
 * macrdna: macrdna_mirror.c
 *
 * Pure-C11 VRAM mirror range planner, bounding-span coalescer, RO exclusion
 * tracker, and NEON / SSE2 / scalar 4 KiB page differ.
 */

#include "macrdna_mirror.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__x86_64__)
#include <emmintrin.h>
#endif

#define MACRDNA_MIRROR_PAGES_PER_BLOCK \
	(MACRDNA_MIRROR_BLOCK_BYTES / MACRDNA_MIRROR_PAGE_BYTES)

struct macrdna_mirror_bitset {
	uint64_t *words;
	size_t num_bits;
	size_t num_words;
};

struct macrdna_mirror_bo {
	uint64_t size;
	size_t num_pages;
	size_t num_blocks;
	enum macrdna_mirror_mode mode;
	bool read_only_gpu;
	bool exact_ranges;
	struct macrdna_mirror_bitset dirty_pages;
	struct macrdna_mirror_bitset dirty_blocks;
	struct macrdna_mirror_bitset gpu_dirty_pages;
	uint8_t *shadow;
};

static bool bitset_init(struct macrdna_mirror_bitset *bs, size_t num_bits)
{
	bs->num_bits = num_bits;
	bs->num_words = (num_bits == 0u) ? 0u : ((num_bits - 1u) / 64u + 1u);
	bs->words = NULL;
	if (bs->num_words == 0u)
		return true;
	if (bs->num_words > SIZE_MAX / sizeof(uint64_t))
		return false;
	bs->words = (uint64_t *)calloc(bs->num_words, sizeof(uint64_t));
	return bs->words != NULL;
}

static void bitset_destroy(struct macrdna_mirror_bitset *bs)
{
	free(bs->words);
	bs->words = NULL;
	bs->num_bits = 0u;
	bs->num_words = 0u;
}

static void bitset_set_bit(struct macrdna_mirror_bitset *bs, size_t bit)
{
	if (bit < bs->num_bits)
		bs->words[bit / 64u] |= (1ULL << (bit % 64u));
}

static void bitset_set_or_clear_range(struct macrdna_mirror_bitset *bs,
				      size_t first_bit, size_t last_bit_excl,
				      bool set)
{
	if (first_bit >= last_bit_excl || first_bit >= bs->num_bits)
		return;
	if (last_bit_excl > bs->num_bits)
		last_bit_excl = bs->num_bits;

	size_t first_word = first_bit / 64u;
	size_t last_word = (last_bit_excl - 1u) / 64u;
	uint64_t first_mask = ~0ULL << (first_bit % 64u);
	size_t last_rem = last_bit_excl % 64u;
	uint64_t last_mask = (last_rem == 0u) ? ~0ULL : ((1ULL << last_rem) - 1ULL);

	if (first_word == last_word) {
		uint64_t mask = first_mask & last_mask;
		if (set)
			bs->words[first_word] |= mask;
		else
			bs->words[first_word] &= ~mask;
		return;
	}

	if (set) {
		bs->words[first_word] |= first_mask;
		for (size_t w = first_word + 1u; w < last_word; w++)
			bs->words[w] = ~0ULL;
		bs->words[last_word] |= last_mask;
	} else {
		bs->words[first_word] &= ~first_mask;
		for (size_t w = first_word + 1u; w < last_word; w++)
			bs->words[w] = 0ULL;
		bs->words[last_word] &= ~last_mask;
	}
}

static void bitset_clear_all(struct macrdna_mirror_bitset *bs)
{
	if (bs->num_words > 0u)
		memset(bs->words, 0, bs->num_words * sizeof(uint64_t));
}

static bool bitset_next_set(const struct macrdna_mirror_bitset *bs,
			    size_t start_bit, size_t end_bit_excl,
			    size_t *out_bit)
{
	if (end_bit_excl > bs->num_bits)
		end_bit_excl = bs->num_bits;
	if (start_bit >= end_bit_excl)
		return false;

	size_t word_idx = start_bit / 64u;
	size_t last_word = (end_bit_excl - 1u) / 64u;
	uint64_t w = bs->words[word_idx] & (~0ULL << (start_bit % 64u));

	for (;;) {
		if (word_idx == last_word) {
			size_t rem = end_bit_excl % 64u;
			if (rem != 0u)
				w &= (1ULL << rem) - 1ULL;
		}
		if (w != 0ULL) {
			*out_bit = word_idx * 64u + (size_t)__builtin_ctzll(w);
			return true;
		}
		if (word_idx == last_word)
			return false;
		word_idx++;
		w = bs->words[word_idx];
	}
}

static size_t bitset_find_run_end(const struct macrdna_mirror_bitset *bs,
				  size_t start_bit, size_t end_bit_excl)
{
	if (end_bit_excl > bs->num_bits)
		end_bit_excl = bs->num_bits;
	if (start_bit >= end_bit_excl)
		return end_bit_excl;

	size_t word_idx = start_bit / 64u;
	size_t last_word = (end_bit_excl - 1u) / 64u;
	uint64_t inv = ~bs->words[word_idx] & (~0ULL << (start_bit % 64u));

	for (;;) {
		if (word_idx == last_word) {
			size_t rem = end_bit_excl % 64u;
			if (rem != 0u)
				inv &= (1ULL << rem) - 1ULL;
		}
		if (inv != 0ULL)
			return word_idx * 64u + (size_t)__builtin_ctzll(inv);
		if (word_idx == last_word)
			return end_bit_excl;
		word_idx++;
		inv = ~bs->words[word_idx];
	}
}

static bool mirror_clamp_page_range(uint64_t bo_size, uint64_t offset,
				    uint64_t length, size_t *first_page,
				    size_t *last_page_excl)
{
	if (bo_size == 0u || length == 0u || offset >= bo_size)
		return false;

	uint64_t avail = bo_size - offset;
	uint64_t clamped_len = (length > avail) ? avail : length;
	uint64_t end = offset + clamped_len;

	*first_page = (size_t)(offset / MACRDNA_MIRROR_PAGE_BYTES);
	*last_page_excl = (size_t)((end - 1u) / MACRDNA_MIRROR_PAGE_BYTES + 1u);
	return *first_page < *last_page_excl;
}

static struct macrdna_mirror_span mirror_pages_to_span(uint64_t bo_size,
						       size_t p_start,
						       size_t p_end_excl)
{
	uint64_t off = (uint64_t)p_start * MACRDNA_MIRROR_PAGE_BYTES;
	uint64_t end = (uint64_t)p_end_excl * MACRDNA_MIRROR_PAGE_BYTES;
	if (end > bo_size)
		end = bo_size;
	struct macrdna_mirror_span span = {
		.offset = off,
		.length = end - off,
	};
	return span;
}

/*
 * Return the [first, last_excl) dirty page bounding interval within 128 KiB
 * block `blk_idx`, restricted to [range_first_page, range_last_page_excl).
 * Relies on MACRDNA_MIRROR_PAGES_PER_BLOCK == 32 (two blocks per uint64_t word).
 */
static bool mirror_block_dirty_bounds(const struct macrdna_mirror_bitset *pages,
				      size_t blk_idx, size_t range_first_page,
				      size_t range_last_page_excl,
				      size_t *b_first_out,
				      size_t *b_last_excl_out)
{
	size_t blk_base = blk_idx * MACRDNA_MIRROR_PAGES_PER_BLOCK;
	size_t p0 = (range_first_page > blk_base) ? range_first_page : blk_base;
	size_t blk_top = blk_base + MACRDNA_MIRROR_PAGES_PER_BLOCK;
	size_t p1 = (range_last_page_excl < blk_top) ? range_last_page_excl : blk_top;
	if (p0 >= p1 || blk_idx / 2u >= pages->num_words)
		return false;

	uint64_t word = pages->words[blk_idx / 2u];
	uint32_t bits = (uint32_t)((blk_idx & 1u) ? (word >> 32u) : word);
	size_t lo = p0 - blk_base;
	size_t hi = p1 - blk_base;
	uint32_t mask = (hi == 32u) ? ~0U : ((1U << hi) - 1U);
	mask &= (~0U << lo);
	bits &= mask;
	if (bits == 0U)
		return false;

	size_t first_in_blk = (size_t)__builtin_ctz(bits);
	size_t last_in_blk = 31u - (size_t)__builtin_clz(bits);
	*b_first_out = blk_base + first_in_blk;
	*b_last_excl_out = blk_base + last_in_blk + 1u;
	return true;
}

static size_t mirror_collect_block_bounds(
	const struct macrdna_mirror_bo *m,
	const struct macrdna_mirror_bitset *pages,
	const struct macrdna_mirror_bitset *blocks, size_t range_first_page,
	size_t range_last_page_excl, struct macrdna_mirror_span *out,
	size_t max_spans, bool bucket_collapse, size_t total_block_spans)
{
	size_t blk_first = range_first_page / MACRDNA_MIRROR_PAGES_PER_BLOCK;
	size_t blk_last_excl =
		(range_last_page_excl - 1u) / MACRDNA_MIRROR_PAGES_PER_BLOCK + 1u;
	size_t count = 0u;
	bool have_cur = false;
	size_t cur_start = 0u;
	size_t cur_end = 0u;

	if (bucket_collapse) {
		for (size_t k = 0u; k < max_spans; k++) {
			out[k].offset = 0u;
			out[k].length = 0u;
		}
	}

	size_t blk = blk_first;
	while (blk < blk_last_excl) {
		if (blocks != NULL &&
		    !bitset_next_set(blocks, blk, blk_last_excl, &blk))
			break;

		size_t bf = 0u;
		size_t bl = 0u;
		if (!mirror_block_dirty_bounds(pages, blk, range_first_page,
					       range_last_page_excl, &bf, &bl)) {
			blk++;
			continue;
		}

		if (!have_cur) {
			have_cur = true;
			cur_start = bf;
			cur_end = bl;
		} else if (cur_end == bf) {
			cur_end = bl;
		} else {
			if (bucket_collapse) {
				size_t bucket = (size_t)(
					((__uint128_t)count * max_spans) /
					total_block_spans);
				struct macrdna_mirror_span sp =
					mirror_pages_to_span(m->size, cur_start,
							     cur_end);
				if (out[bucket].length == 0u) {
					out[bucket] = sp;
				} else {
					out[bucket].length =
						(sp.offset + sp.length) -
						out[bucket].offset;
				}
			} else if (count < max_spans) {
				out[count] = mirror_pages_to_span(
					m->size, cur_start, cur_end);
			}
			count++;
			cur_start = bf;
			cur_end = bl;
		}
		blk++;
	}

	if (have_cur) {
		if (bucket_collapse) {
			size_t bucket =
				(size_t)(((__uint128_t)count * max_spans) /
					 total_block_spans);
			struct macrdna_mirror_span sp =
				mirror_pages_to_span(m->size, cur_start, cur_end);
			if (out[bucket].length == 0u) {
				out[bucket] = sp;
			} else {
				out[bucket].length = (sp.offset + sp.length) -
						     out[bucket].offset;
			}
		} else if (count < max_spans) {
			out[count] =
				mirror_pages_to_span(m->size, cur_start, cur_end);
		}
		count++;
	}

	return bucket_collapse ? max_spans : count;
}

static size_t mirror_collect_spans_in_range(
	const struct macrdna_mirror_bo *m,
	const struct macrdna_mirror_bitset *pages,
	const struct macrdna_mirror_bitset *blocks, size_t range_first_page,
	size_t range_last_page_excl, bool exact_ranges,
	struct macrdna_mirror_span *out, size_t max_spans,
	bool *used_coalescing_out)
{
	if (used_coalescing_out != NULL)
		*used_coalescing_out = false;
	if (m == NULL || out == NULL || max_spans == 0u || m->num_pages == 0u)
		return 0u;
	if (range_last_page_excl > m->num_pages)
		range_last_page_excl = m->num_pages;
	if (range_first_page >= range_last_page_excl)
		return 0u;

	if (exact_ranges) {
		size_t p = range_first_page;
		size_t n = 0u;
		bool exceeded = false;

		while (bitset_next_set(pages, p, range_last_page_excl, &p)) {
			size_t run_end =
				bitset_find_run_end(pages, p + 1u,
						    range_last_page_excl);
			if (n < max_spans) {
				out[n] = mirror_pages_to_span(m->size, p,
							      run_end);
				n++;
			} else {
				exceeded = true;
				break;
			}
			p = run_end;
		}
		if (!exceeded)
			return n;
	}

	size_t blk_spans = mirror_collect_block_bounds(
		m, pages, blocks, range_first_page, range_last_page_excl, out,
		max_spans, false, 0u);
	if (blk_spans == 0u)
		return 0u;

	if (used_coalescing_out != NULL)
		*used_coalescing_out = true;

	if (blk_spans <= max_spans)
		return blk_spans;

	return mirror_collect_block_bounds(
		m, pages, blocks, range_first_page, range_last_page_excl, out,
		max_spans, true, blk_spans);
}

static void mirror_record_submit_stats(struct macrdna_mirror_stats *stats,
				       const struct macrdna_mirror_span *spans,
				       size_t nspans, bool used_coalescing)
{
	if (stats == NULL || nspans == 0u)
		return;

	uint64_t total_bytes = 0u;
	for (size_t i = 0u; i < nspans; i++)
		total_bytes += spans[i].length;

	stats->sync_submits += 1u;
	stats->sdma_ranges += (uint64_t)nspans;
	stats->sdma_bytes += total_bytes;
	if (used_coalescing)
		stats->coalesced_spans += (uint64_t)nspans;
}

struct macrdna_mirror_bo *macrdna_mirror_bo_create(uint64_t size,
						   enum macrdna_mirror_mode mode,
						   bool read_only_gpu,
						   bool exact_ranges)
{
	if (mode != MACRDNA_MIRROR_WRITER_DECLARED &&
	    mode != MACRDNA_MIRROR_DIFF_SCAN)
		return NULL;

	uint64_t pages_u64 =
		(size == 0u) ? 0u : ((size - 1u) / MACRDNA_MIRROR_PAGE_BYTES + 1u);
	if (pages_u64 > SIZE_MAX / MACRDNA_MIRROR_PAGE_BYTES)
		return NULL;

	size_t num_pages = (size_t)pages_u64;
	size_t num_blocks =
		(num_pages == 0u)
			? 0u
			: ((num_pages - 1u) / MACRDNA_MIRROR_PAGES_PER_BLOCK + 1u);

	struct macrdna_mirror_bo *m =
		(struct macrdna_mirror_bo *)calloc(1u, sizeof(*m));
	if (m == NULL)
		return NULL;

	m->size = size;
	m->num_pages = num_pages;
	m->num_blocks = num_blocks;
	m->mode = mode;
	m->read_only_gpu = read_only_gpu;
	m->exact_ranges = exact_ranges;

	if (!bitset_init(&m->dirty_pages, num_pages) ||
	    !bitset_init(&m->dirty_blocks, num_blocks) ||
	    (!read_only_gpu && !bitset_init(&m->gpu_dirty_pages, num_pages))) {
		macrdna_mirror_bo_destroy(m);
		return NULL;
	}

	return m;
}

void macrdna_mirror_bo_destroy(struct macrdna_mirror_bo *m)
{
	if (m == NULL)
		return;
	bitset_destroy(&m->dirty_pages);
	bitset_destroy(&m->dirty_blocks);
	bitset_destroy(&m->gpu_dirty_pages);
	free(m->shadow);
	free(m);
}

void macrdna_mirror_mark_dirty(struct macrdna_mirror_bo *m, uint64_t offset,
			       uint64_t length)
{
	if (m == NULL)
		return;

	size_t first_page = 0u;
	size_t last_page_excl = 0u;
	if (!mirror_clamp_page_range(m->size, offset, length, &first_page,
				     &last_page_excl))
		return;

	bitset_set_or_clear_range(&m->dirty_pages, first_page, last_page_excl,
				  true);
	size_t first_blk = first_page / MACRDNA_MIRROR_PAGES_PER_BLOCK;
	size_t last_blk_excl =
		(last_page_excl - 1u) / MACRDNA_MIRROR_PAGES_PER_BLOCK + 1u;
	bitset_set_or_clear_range(&m->dirty_blocks, first_blk, last_blk_excl,
				  true);
}

size_t macrdna_mirror_collect_writer_spans(struct macrdna_mirror_bo *m,
					   struct macrdna_mirror_span *out,
					   size_t max_spans,
					   struct macrdna_mirror_stats *stats)
{
	if (m == NULL || out == NULL || max_spans == 0u || m->num_pages == 0u)
		return 0u;

	bool used_coalescing = false;
	size_t n = mirror_collect_spans_in_range(
		m, &m->dirty_pages, &m->dirty_blocks, 0u, m->num_pages,
		m->exact_ranges, out, max_spans, &used_coalescing);
	if (n == 0u)
		return 0u;

	bitset_clear_all(&m->dirty_pages);
	bitset_clear_all(&m->dirty_blocks);
	mirror_record_submit_stats(stats, out, n, used_coalescing);
	return n;
}

size_t macrdna_mirror_scan_diff_spans(struct macrdna_mirror_bo *m,
				      const void *host_ptr,
				      struct macrdna_mirror_span *out,
				      size_t max_spans,
				      struct macrdna_mirror_stats *stats)
{
	if (m == NULL || host_ptr == NULL || out == NULL || max_spans == 0u ||
	    m->num_pages == 0u || m->mode != MACRDNA_MIRROR_DIFF_SCAN)
		return 0u;

	if (m->shadow == NULL) {
		size_t shadow_bytes = m->num_pages * MACRDNA_MIRROR_PAGE_BYTES;
		m->shadow = (uint8_t *)calloc(1u, shadow_bytes);
		if (m->shadow == NULL)
			return 0u;
	}

	const uint8_t *src = (const uint8_t *)host_ptr;
	size_t dirty_count = 0u;

	for (size_t p = 0u; p < m->num_pages; p++) {
		uint64_t page_off = (uint64_t)p * MACRDNA_MIRROR_PAGE_BYTES;
		uint64_t rem = m->size - page_off;
		size_t valid_bytes = (rem >= MACRDNA_MIRROR_PAGE_BYTES)
					     ? MACRDNA_MIRROR_PAGE_BYTES
					     : (size_t)rem;
		const uint8_t *hp = src + page_off;
		uint8_t *sp = m->shadow + page_off;
		bool dirty;

		if (valid_bytes == MACRDNA_MIRROR_PAGE_BYTES)
			dirty = macrdna_mirror_page_diff_4k(hp, sp);
		else
			dirty = (memcmp(hp, sp, valid_bytes) != 0);

		if (dirty) {
			memcpy(sp, hp, valid_bytes);
			bitset_set_bit(&m->dirty_pages, p);
			bitset_set_bit(&m->dirty_blocks,
				       p / MACRDNA_MIRROR_PAGES_PER_BLOCK);
			dirty_count++;
		}
	}

	if (stats != NULL) {
		stats->diff_pages_scanned += (uint64_t)m->num_pages;
		stats->diff_pages_dirty += (uint64_t)dirty_count;
	}

	bool used_coalescing = false;
	size_t n = mirror_collect_spans_in_range(
		m, &m->dirty_pages, &m->dirty_blocks, 0u, m->num_pages,
		m->exact_ranges, out, max_spans, &used_coalescing);
	if (n == 0u)
		return 0u;

	bitset_clear_all(&m->dirty_pages);
	bitset_clear_all(&m->dirty_blocks);
	mirror_record_submit_stats(stats, out, n, used_coalescing);
	return n;
}

void macrdna_mirror_mark_gpu_dirty(struct macrdna_mirror_bo *m, uint64_t offset,
				   uint64_t length)
{
	if (m == NULL || m->read_only_gpu)
		return;

	size_t first_page = 0u;
	size_t last_page_excl = 0u;
	if (!mirror_clamp_page_range(m->size, offset, length, &first_page,
				     &last_page_excl))
		return;

	bitset_set_or_clear_range(&m->gpu_dirty_pages, first_page,
				  last_page_excl, true);
}

size_t macrdna_mirror_take_gpu_dirty_in_span(struct macrdna_mirror_bo *m,
					     uint64_t span_offset,
					     uint64_t span_length,
					     struct macrdna_mirror_span *out,
					     size_t max_spans)
{
	if (m == NULL || m->read_only_gpu || out == NULL || max_spans == 0u)
		return 0u;

	size_t first_page = 0u;
	size_t last_page_excl = 0u;
	if (!mirror_clamp_page_range(m->size, span_offset, span_length,
				     &first_page, &last_page_excl))
		return 0u;

	size_t n = mirror_collect_spans_in_range(
		m, &m->gpu_dirty_pages, NULL, first_page, last_page_excl,
		m->exact_ranges, out, max_spans, NULL);
	if (n == 0u)
		return 0u;

	/* Clamp emitted endpoints strictly to the requested byte span. */
	uint64_t avail = m->size - span_offset;
	uint64_t span_end =
		span_offset + ((span_length > avail) ? avail : span_length);
	for (size_t i = 0u; i < n; i++) {
		uint64_t s0 = out[i].offset;
		uint64_t s1 = s0 + out[i].length;
		if (s0 < span_offset)
			s0 = span_offset;
		if (s1 > span_end)
			s1 = span_end;
		out[i].offset = s0;
		out[i].length = (s1 > s0) ? (s1 - s0) : 0u;
	}

	/*
	 * Clear only 4 KiB pages fully covered by [span_offset, span_end)
	 * (or up to BO end) so unconsumed sub-page bytes on partially
	 * covered boundary pages remain dirty until taken.
	 */
	size_t clear_first =
		(span_offset == 0u)
			? 0u
			: (size_t)((span_offset - 1u) /
					   MACRDNA_MIRROR_PAGE_BYTES +
				   1u);
	size_t clear_last_excl =
		(span_end >= m->size)
			? last_page_excl
			: (size_t)(span_end / MACRDNA_MIRROR_PAGE_BYTES);
	if (clear_first < clear_last_excl) {
		bitset_set_or_clear_range(&m->gpu_dirty_pages, clear_first,
					  clear_last_excl, false);
	}
	return n;
}

bool macrdna_mirror_page_diff_4k(const void *a, const void *b)
{
	if (a == NULL || b == NULL)
		return a != b;
	if (a == b)
		return false;

	const uint8_t *pa = (const uint8_t *)a;
	const uint8_t *pb = (const uint8_t *)b;

#if defined(__aarch64__)
	uint64x2_t acc0 = vdupq_n_u64(0);
	uint64x2_t acc1 = vdupq_n_u64(0);
	uint64x2_t acc2 = vdupq_n_u64(0);
	uint64x2_t acc3 = vdupq_n_u64(0);

	for (size_t i = 0u; i < MACRDNA_MIRROR_PAGE_BYTES; i += 64u) {
		uint64x2_t a0 = vreinterpretq_u64_u8(vld1q_u8(pa + i));
		uint64x2_t b0 = vreinterpretq_u64_u8(vld1q_u8(pb + i));
		uint64x2_t a1 = vreinterpretq_u64_u8(vld1q_u8(pa + i + 16u));
		uint64x2_t b1 = vreinterpretq_u64_u8(vld1q_u8(pb + i + 16u));
		uint64x2_t a2 = vreinterpretq_u64_u8(vld1q_u8(pa + i + 32u));
		uint64x2_t b2 = vreinterpretq_u64_u8(vld1q_u8(pb + i + 32u));
		uint64x2_t a3 = vreinterpretq_u64_u8(vld1q_u8(pa + i + 48u));
		uint64x2_t b3 = vreinterpretq_u64_u8(vld1q_u8(pb + i + 48u));

		acc0 = vorrq_u64(acc0, veorq_u64(a0, b0));
		acc1 = vorrq_u64(acc1, veorq_u64(a1, b1));
		acc2 = vorrq_u64(acc2, veorq_u64(a2, b2));
		acc3 = vorrq_u64(acc3, veorq_u64(a3, b3));

		if ((i & 511u) == 448u) {
			uint64x2_t combined =
				vorrq_u64(vorrq_u64(acc0, acc1),
					  vorrq_u64(acc2, acc3));
			if (vmaxvq_u32(vreinterpretq_u32_u64(combined)) != 0u)
				return true;
		}
	}
	return false;
#elif defined(__x86_64__)
	__m128i acc0 = _mm_setzero_si128();
	__m128i acc1 = _mm_setzero_si128();
	const __m128i zero = _mm_setzero_si128();

	for (size_t i = 0u; i < MACRDNA_MIRROR_PAGE_BYTES; i += 32u) {
		__m128i a0, b0, a1, b1;
		memcpy(&a0, pa + i, sizeof(a0));
		memcpy(&b0, pb + i, sizeof(b0));
		memcpy(&a1, pa + i + 16u, sizeof(a1));
		memcpy(&b1, pb + i + 16u, sizeof(b1));

		acc0 = _mm_or_si128(acc0, _mm_xor_si128(a0, b0));
		acc1 = _mm_or_si128(acc1, _mm_xor_si128(a1, b1));
	}
	__m128i combined = _mm_or_si128(acc0, acc1);
	return _mm_movemask_epi8(_mm_cmpeq_epi8(combined, zero)) != 0xffff;
#else
	uint64_t acc = 0ULL;
	for (size_t i = 0u; i < MACRDNA_MIRROR_PAGE_BYTES; i += sizeof(uint64_t)) {
		uint64_t va = 0ULL;
		uint64_t vb = 0ULL;
		memcpy(&va, pa + i, sizeof(va));
		memcpy(&vb, pb + i, sizeof(vb));
		acc |= (va ^ vb);
	}
	return acc != 0ULL;
#endif
}
