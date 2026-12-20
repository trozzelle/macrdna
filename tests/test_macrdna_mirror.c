/*
 * macrdna: test_macrdna_mirror.c
 *
 * Offline unit test suite for the pure-C11 VRAM mirror range planner,
 * coalescer, RO isolation tracker, and 4 KiB page differ (macrdna_mirror.c).
 * Runs under ASan/UBSan on arm64 and UBSan on x86_64.
 */

#include "macrdna_mirror.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                               \
	do {                                                                      \
		if (!(cond)) {                                                    \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,   \
				#cond);                                           \
			return 1;                                                 \
		}                                                                 \
	} while (0)

static bool span_covers_page(const struct macrdna_mirror_span *spans,
			     size_t nspans, uint64_t page_offset)
{
	uint64_t page_end = page_offset + MACRDNA_MIRROR_PAGE_BYTES;
	for (size_t i = 0; i < nspans; i++) {
		uint64_t s0 = spans[i].offset;
		uint64_t s1 = s0 + spans[i].length;
		if (s0 <= page_offset && page_end <= s1)
			return true;
	}
	return false;
}

static int test_writer_declared_exact_disjoint(void)
{
	struct macrdna_mirror_bo *m = macrdna_mirror_bo_create(
		64u * 1024u, MACRDNA_MIRROR_WRITER_DECLARED, true, true);
	CHECK(m != NULL);

	/* Mark [0, 64) and [8192, 8256); page [4096, 8192) is untouched. */
	macrdna_mirror_mark_dirty(m, 0u, 64u);
	macrdna_mirror_mark_dirty(m, 8192u, 64u);

	struct macrdna_mirror_span spans[16];
	struct macrdna_mirror_stats stats;
	memset(&stats, 0, sizeof(stats));

	size_t n = macrdna_mirror_collect_writer_spans(m, spans, 16u, &stats);
	CHECK(n == 2u);
	CHECK(spans[0].offset == 0u && spans[0].length == 4096u);
	CHECK(spans[1].offset == 8192u && spans[1].length == 4096u);
	CHECK(stats.sync_submits == 1u);
	CHECK(stats.sdma_ranges == 2u);
	CHECK(stats.sdma_bytes == 8192u);
	CHECK(stats.coalesced_spans == 0u);

	/* Subsequent collect without new writes must emit nothing. */
	n = macrdna_mirror_collect_writer_spans(m, spans, 16u, &stats);
	CHECK(n == 0u);
	CHECK(stats.sync_submits == 1u);

	macrdna_mirror_bo_destroy(m);
	return 0;
}

static int test_writer_declared_adjacent_merge_and_clamp(void)
{
	struct macrdna_mirror_bo *m = macrdna_mirror_bo_create(
		64u * 1024u, MACRDNA_MIRROR_WRITER_DECLARED, false, true);
	CHECK(m != NULL);

	macrdna_mirror_mark_dirty(m, 0u, 4096u);
	macrdna_mirror_mark_dirty(m, 4096u, 4096u);

	struct macrdna_mirror_span spans[8];
	size_t n = macrdna_mirror_collect_writer_spans(m, spans, 8u, NULL);
	CHECK(n == 1u);
	CHECK(spans[0].offset == 0u);
	CHECK(spans[0].length == 8192u);

	/* Boundary clamping and overflow-safe marking. */
	macrdna_mirror_mark_dirty(m, 64u * 1024u, 4096u); /* out of bounds */
	macrdna_mirror_mark_dirty(m, 0u, 0u);             /* zero length */
	n = macrdna_mirror_collect_writer_spans(m, spans, 8u, NULL);
	CHECK(n == 0u);

	macrdna_mirror_mark_dirty(m, 60u * 1024u + 100u, UINT64_MAX);
	n = macrdna_mirror_collect_writer_spans(m, spans, 8u, NULL);
	CHECK(n == 1u);
	CHECK(spans[0].offset == 60u * 1024u);
	CHECK(spans[0].length == 4096u);

	macrdna_mirror_bo_destroy(m);
	return 0;
}

static int test_diff_scan_16mib_and_idempotency(void)
{
	uint8_t *host = (uint8_t *)calloc(1u, MACRDNA_MIRROR_CHUNK_BYTES);
	CHECK(host != NULL);

	struct macrdna_mirror_bo *m = macrdna_mirror_bo_create(
		MACRDNA_MIRROR_CHUNK_BYTES, MACRDNA_MIRROR_DIFF_SCAN, false,
		true);
	CHECK(m != NULL);

	host[0x1003u] = 0x5Au;
	host[0x30000u] = 0xA5u;

	struct macrdna_mirror_span spans[128];
	struct macrdna_mirror_stats stats;
	memset(&stats, 0, sizeof(stats));

	size_t n = macrdna_mirror_scan_diff_spans(m, host, spans, 128u, &stats);
	CHECK(n == 2u);
	CHECK(spans[0].offset == 0x1000u && spans[0].length == 4096u);
	CHECK(spans[1].offset == 0x30000u && spans[1].length == 4096u);
	CHECK(stats.sync_submits == 1u);
	CHECK(stats.sdma_ranges == 2u);
	CHECK(stats.sdma_bytes == 8192u);
	CHECK(stats.diff_pages_scanned == 4096u);
	CHECK(stats.diff_pages_dirty == 2u);

	/* Re-scan with no further modifications must return 0 spans. */
	n = macrdna_mirror_scan_diff_spans(m, host, spans, 128u, &stats);
	CHECK(n == 0u);
	CHECK(stats.sync_submits == 1u);
	CHECK(stats.diff_pages_scanned == 8192u);
	CHECK(stats.diff_pages_dirty == 2u);

	/* Modify one more page and confirm only that page is reported. */
	host[0x2005u] = 0x11u;
	n = macrdna_mirror_scan_diff_spans(m, host, spans, 128u, &stats);
	CHECK(n == 1u);
	CHECK(spans[0].offset == 0x2000u && spans[0].length == 4096u);
	CHECK(stats.sync_submits == 2u);
	CHECK(stats.diff_pages_dirty == 3u);

	macrdna_mirror_bo_destroy(m);
	free(host);
	return 0;
}

static int test_bounding_span_coalescing_zero_drops(void)
{
	struct macrdna_mirror_bo *m = macrdna_mirror_bo_create(
		MACRDNA_MIRROR_CHUNK_BYTES, MACRDNA_MIRROR_WRITER_DECLARED,
		false, true);
	CHECK(m != NULL);

	/* 200 alternating dirty pages -> 200 exact runs (> max_spans=128). */
	for (size_t i = 0u; i < 200u; i++) {
		uint64_t off = (uint64_t)(i * 2u) * MACRDNA_MIRROR_PAGE_BYTES;
		macrdna_mirror_mark_dirty(m, off, 64u);
	}

	struct macrdna_mirror_span spans[128];
	struct macrdna_mirror_stats stats;
	memset(&stats, 0, sizeof(stats));

	size_t n = macrdna_mirror_collect_writer_spans(m, spans, 128u, &stats);
	CHECK(n > 0u && n <= 128u);
	/* 200 alternating pages span 13 blocks of 128 KiB (pages 0..398). */
	CHECK(n == 13u);
	CHECK(stats.coalesced_spans == 13u);
	CHECK(spans[0].offset == 0u);
	CHECK(spans[n - 1u].offset + spans[n - 1u].length == 399u * 4096u);

	for (size_t i = 0u; i < 12u; i++) {
		CHECK(spans[i].offset == i * MACRDNA_MIRROR_BLOCK_BYTES);
		CHECK(spans[i].length == 31u * MACRDNA_MIRROR_PAGE_BYTES);
	}

	for (size_t i = 0u; i < 200u; i++) {
		uint64_t off = (uint64_t)(i * 2u) * MACRDNA_MIRROR_PAGE_BYTES;
		CHECK(span_covers_page(spans, n, off));
	}
	for (size_t i = 1u; i < n; i++) {
		CHECK(spans[i - 1u].offset + spans[i - 1u].length <
		      spans[i].offset);
	}

	/* Verify bucket collapse when even per-block spans exceed max_spans. */
	for (size_t i = 0u; i < 200u; i++) {
		uint64_t off = (uint64_t)(i * 2u) * MACRDNA_MIRROR_PAGE_BYTES;
		macrdna_mirror_mark_dirty(m, off, 64u);
	}
	n = macrdna_mirror_collect_writer_spans(m, spans, 4u, &stats);
	CHECK(n == 4u);
	for (size_t i = 0u; i < 200u; i++) {
		uint64_t off = (uint64_t)(i * 2u) * MACRDNA_MIRROR_PAGE_BYTES;
		CHECK(span_covers_page(spans, n, off));
	}

	/* max_spans = 1 collapses to single [b_first, b_last] BO bounding span. */
	for (size_t i = 0u; i < 200u; i++) {
		uint64_t off = (uint64_t)(i * 2u) * MACRDNA_MIRROR_PAGE_BYTES;
		macrdna_mirror_mark_dirty(m, off, 64u);
	}
	n = macrdna_mirror_collect_writer_spans(m, spans, 1u, &stats);
	CHECK(n == 1u);
	CHECK(spans[0].offset == 0u);
	CHECK(spans[0].length == 399u * 4096u);

	macrdna_mirror_bo_destroy(m);

	/* Diff-scan bounding-span coalescing when dirty runs exceed max_spans. */
	uint8_t *diff_host = (uint8_t *)calloc(1u, 1024u * 1024u);
	CHECK(diff_host != NULL);
	struct macrdna_mirror_bo *dm = macrdna_mirror_bo_create(
		1024u * 1024u, MACRDNA_MIRROR_DIFF_SCAN, false, true);
	CHECK(dm != NULL);
	for (size_t i = 0u; i < 40u; i++)
		diff_host[(i * 2u) * MACRDNA_MIRROR_PAGE_BYTES + 7u] = 0x3Cu;

	memset(&stats, 0, sizeof(stats));
	n = macrdna_mirror_scan_diff_spans(dm, diff_host, spans, 8u, &stats);
	CHECK(n > 0u && n <= 8u);
	CHECK(stats.diff_pages_dirty == 40u);
	CHECK(stats.coalesced_spans == n);
	for (size_t i = 0u; i < 40u; i++)
		CHECK(span_covers_page(spans, n,
				       (uint64_t)(i * 2u) *
					       MACRDNA_MIRROR_PAGE_BYTES));
	CHECK(macrdna_mirror_scan_diff_spans(dm, diff_host, spans, 8u, &stats) ==
	      0u);

	macrdna_mirror_bo_destroy(dm);
	free(diff_host);
	return 0;
}

static int test_ro_isolation_and_gpu_dirty_intersection(void)
{
	struct macrdna_mirror_span spans[16];

	/* RO BO must never track or return gpu_dirty spans. */
	struct macrdna_mirror_bo *ro = macrdna_mirror_bo_create(
		256u * 1024u, MACRDNA_MIRROR_WRITER_DECLARED, true, true);
	CHECK(ro != NULL);
	macrdna_mirror_mark_gpu_dirty(ro, 0u, 8192u);
	macrdna_mirror_mark_gpu_dirty(ro, 131072u, 4096u);
	CHECK(macrdna_mirror_take_gpu_dirty_in_span(ro, 0u, 256u * 1024u, spans,
						    16u) == 0u);
	macrdna_mirror_bo_destroy(ro);

	/* Writable BO intersects gpu_dirty strictly within [span_offset, span_end). */
	struct macrdna_mirror_bo *rw = macrdna_mirror_bo_create(
		512u * 1024u, MACRDNA_MIRROR_WRITER_DECLARED, false, true);
	CHECK(rw != NULL);

	macrdna_mirror_mark_gpu_dirty(rw, 0u, 4096u);
	macrdna_mirror_mark_gpu_dirty(rw, 8192u, 4096u);
	macrdna_mirror_mark_gpu_dirty(rw, 131072u, 4096u);
	macrdna_mirror_mark_gpu_dirty(rw, 262144u, 4096u);

	size_t n = macrdna_mirror_take_gpu_dirty_in_span(rw, 0u, 131072u, spans,
							 16u);
	CHECK(n == 2u);
	CHECK(spans[0].offset == 0u && spans[0].length == 4096u);
	CHECK(spans[1].offset == 8192u && spans[1].length == 4096u);

	/* Re-taking block 0 returns 0; blocks 1 and 2 remain intact. */
	CHECK(macrdna_mirror_take_gpu_dirty_in_span(rw, 0u, 131072u, spans,
						    16u) == 0u);

	n = macrdna_mirror_take_gpu_dirty_in_span(rw, 131072u, 131072u, spans,
						  16u);
	CHECK(n == 1u);
	CHECK(spans[0].offset == 131072u && spans[0].length == 4096u);

	n = macrdna_mirror_take_gpu_dirty_in_span(rw, 262144u, 131072u, spans,
						  16u);
	CHECK(n == 1u);
	CHECK(spans[0].offset == 262144u && spans[0].length == 4096u);

	/* Coalescing inside span must not leak into untouched neighboring blocks. */
	for (size_t i = 0u; i < 8u; i++) {
		macrdna_mirror_mark_gpu_dirty(rw, (i * 2u) * 4096u, 64u);
	}
	macrdna_mirror_mark_gpu_dirty(rw, 262144u, 4096u);
	n = macrdna_mirror_take_gpu_dirty_in_span(rw, 0u, 131072u, spans, 2u);
	CHECK(n == 1u);
	CHECK(spans[0].offset == 0u && spans[0].length == 15u * 4096u);
	n = macrdna_mirror_take_gpu_dirty_in_span(rw, 262144u, 131072u, spans,
						  16u);
	CHECK(n == 1u);
	CHECK(spans[0].offset == 262144u && spans[0].length == 4096u);

	/*
	 * Partially covered boundary pages must stay dirty until a full page
	 * is consumed.
	 */
	macrdna_mirror_mark_gpu_dirty(rw, 0u, 4096u);
	n = macrdna_mirror_take_gpu_dirty_in_span(rw, 0u, 2048u, spans, 16u);
	CHECK(n == 1u);
	CHECK(spans[0].offset == 0u && spans[0].length == 2048u);

	n = macrdna_mirror_take_gpu_dirty_in_span(rw, 2048u, 2048u, spans, 16u);
	CHECK(n == 1u);
	CHECK(spans[0].offset == 2048u && spans[0].length == 2048u);

	n = macrdna_mirror_take_gpu_dirty_in_span(rw, 0u, 4096u, spans, 16u);
	CHECK(n == 1u);
	CHECK(spans[0].offset == 0u && spans[0].length == 4096u);
	CHECK(macrdna_mirror_take_gpu_dirty_in_span(rw, 0u, 4096u, spans,
						    16u) == 0u);

	/*
	 * Multi-page span [2048, 10240) clears only the fully covered middle
	 * page [4096, 8192), leaving boundary pages [0, 4096) and [8192, 12288)
	 * dirty.
	 */
	macrdna_mirror_mark_gpu_dirty(rw, 0u, 12288u);
	n = macrdna_mirror_take_gpu_dirty_in_span(rw, 2048u, 8192u, spans, 16u);
	CHECK(n == 1u);
	CHECK(spans[0].offset == 2048u && spans[0].length == 8192u);

	n = macrdna_mirror_take_gpu_dirty_in_span(rw, 0u, 12288u, spans, 16u);
	CHECK(n == 2u);
	CHECK(spans[0].offset == 0u && spans[0].length == 4096u);
	CHECK(spans[1].offset == 8192u && spans[1].length == 4096u);
	CHECK(macrdna_mirror_take_gpu_dirty_in_span(rw, 0u, 12288u, spans,
						    16u) == 0u);

	macrdna_mirror_bo_destroy(rw);
	return 0;
}

static int test_page_diff_4k_all_offsets_parity(void)
{
	/* Extra tail padding verifies unaligned 4 KiB pointer handling under ASan. */
	uint8_t *buf_a = (uint8_t *)malloc(MACRDNA_MIRROR_PAGE_BYTES + 16u);
	uint8_t *buf_b = (uint8_t *)malloc(MACRDNA_MIRROR_PAGE_BYTES + 16u);
	CHECK(buf_a != NULL && buf_b != NULL);

	for (size_t shift = 0u; shift < 16u; shift += 3u) {
		uint8_t *a = buf_a + shift;
		uint8_t *b = buf_b + shift;

		for (size_t i = 0u; i < MACRDNA_MIRROR_PAGE_BYTES; i++)
			a[i] = (uint8_t)((i * 131u + shift) & 0xFFu);
		memcpy(b, a, MACRDNA_MIRROR_PAGE_BYTES);

		CHECK(!macrdna_mirror_page_diff_4k(a, b));
		CHECK((memcmp(a, b, MACRDNA_MIRROR_PAGE_BYTES) != 0) == false);

		if (shift == 0u || shift == 3u) {
			for (size_t pos = 0u; pos < MACRDNA_MIRROR_PAGE_BYTES;
			     pos++) {
				b[pos] ^= 0x01u;
				bool got = macrdna_mirror_page_diff_4k(a, b);
				bool exp =
					memcmp(a, b, MACRDNA_MIRROR_PAGE_BYTES) !=
					0;
				CHECK(got == true && got == exp);
				b[pos] ^= 0x01u;
				CHECK(!macrdna_mirror_page_diff_4k(a, b));
			}
		}
	}

	free(buf_a);
	free(buf_b);
	return 0;
}

static int test_large_550mib_and_unaligned_tail(void)
{
	const uint64_t size_550m = 550ULL * 1024ULL * 1024ULL;
	struct macrdna_mirror_bo *big = macrdna_mirror_bo_create(
		size_550m, MACRDNA_MIRROR_WRITER_DECLARED, true, true);
	CHECK(big != NULL);

	const uint64_t offsets[4] = {
		0u,
		256ULL * 1024ULL * 1024ULL,
		512ULL * 1024ULL * 1024ULL,
		549ULL * 1024ULL * 1024ULL + 4096u,
	};
	for (size_t i = 0u; i < 4u; i++)
		macrdna_mirror_mark_dirty(big, offsets[i], 128u);

	struct macrdna_mirror_span spans[8];
	size_t n = macrdna_mirror_collect_writer_spans(big, spans, 8u, NULL);
	CHECK(n == 4u);
	for (size_t i = 0u; i < 4u; i++) {
		CHECK(spans[i].offset == offsets[i]);
		CHECK(spans[i].length == 4096u);
	}
	macrdna_mirror_bo_destroy(big);

	/* Non-4K-aligned BO size in DIFF_SCAN must not read OOB under ASan. */
	const uint64_t unaligned_size = 5000u;
	uint8_t *tail_buf = (uint8_t *)calloc(1u, unaligned_size);
	CHECK(tail_buf != NULL);

	struct macrdna_mirror_bo *small = macrdna_mirror_bo_create(
		unaligned_size, MACRDNA_MIRROR_DIFF_SCAN, false, true);
	CHECK(small != NULL);

	tail_buf[4999u] = 0x7Eu;
	n = macrdna_mirror_scan_diff_spans(small, tail_buf, spans, 8u, NULL);
	CHECK(n == 1u);
	CHECK(spans[0].offset == 4096u);
	CHECK(spans[0].length == unaligned_size - 4096u);
	CHECK(macrdna_mirror_scan_diff_spans(small, tail_buf, spans, 8u, NULL) ==
	      0u);

	macrdna_mirror_bo_destroy(small);
	free(tail_buf);

	/* Zero-size BO and invalid mode handling. */
	CHECK(macrdna_mirror_bo_create(0u, (enum macrdna_mirror_mode)99, true,
				       true) == NULL);
	struct macrdna_mirror_bo *empty = macrdna_mirror_bo_create(
		0u, MACRDNA_MIRROR_WRITER_DECLARED, true, true);
	CHECK(empty != NULL);
	macrdna_mirror_mark_dirty(empty, 0u, 4096u);
	CHECK(macrdna_mirror_collect_writer_spans(empty, spans, 8u, NULL) == 0u);
	macrdna_mirror_bo_destroy(empty);
	return 0;
}

int main(void)
{
	if (test_writer_declared_exact_disjoint() != 0)
		return 1;
	if (test_writer_declared_adjacent_merge_and_clamp() != 0)
		return 1;
	if (test_diff_scan_16mib_and_idempotency() != 0)
		return 1;
	if (test_bounding_span_coalescing_zero_drops() != 0)
		return 1;
	if (test_ro_isolation_and_gpu_dirty_intersection() != 0)
		return 1;
	if (test_page_diff_4k_all_offsets_parity() != 0)
		return 1;
	if (test_large_550mib_and_unaligned_tail() != 0)
		return 1;

	printf("PASS: test_macrdna_mirror\n");
	return 0;
}
