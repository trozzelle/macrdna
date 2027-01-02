/*
 * macrdna: macrdna_mirror.h
 *
 * Pure-C11 VRAM mirror range planner, coalescer, and 4 KiB page differ.
 * Zero Mesa, DRM, or TinyGPU dependencies; safe for universal arm64 + x86_64
 * builds and standalone ASan/UBSan verification.
 */
#ifndef MACRDNA_MIRROR_H
#define MACRDNA_MIRROR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MACRDNA_MIRROR_PAGE_BYTES 4096u
#define MACRDNA_MIRROR_BLOCK_BYTES 131072u
#define MACRDNA_MIRROR_CHUNK_BYTES (16u * 1024u * 1024u)

enum macrdna_mirror_mode {
	MACRDNA_MIRROR_WRITER_DECLARED = 0,
	MACRDNA_MIRROR_DIFF_SCAN = 1,
};

struct macrdna_mirror_span {
	uint64_t offset;
	uint64_t length;
};

struct macrdna_mirror_stats {
	uint64_t sync_submits;
	uint64_t sdma_ranges;
	uint64_t sdma_bytes;
	uint64_t diff_pages_scanned;
	uint64_t diff_pages_dirty;
	uint64_t coalesced_spans;
};

struct macrdna_mirror_bo;

/*
 * Allocate per-BO mirror tracking state for a buffer of `size` bytes.
 * Returns NULL on invalid mode or allocation failure.
 */
struct macrdna_mirror_bo *macrdna_mirror_bo_create(uint64_t size, enum macrdna_mirror_mode mode,
                                                   bool read_only_gpu, bool exact_ranges);

/* Destroy mirror tracking state and any lazy page fingerprint table. */
void macrdna_mirror_bo_destroy(struct macrdna_mirror_bo *m);

/*
 * Record CPU writes in [offset, offset + length) in writer-declared mode.
 * Safely clamps to the BO bounds and handles integer overflow.
 */
void macrdna_mirror_mark_dirty(struct macrdna_mirror_bo *m, uint64_t offset, uint64_t length);

/*
 * Collect and clear pending writer-declared dirty spans into `out[0..max_spans-1]`.
 * When `exact_ranges` is true, adjacent dirty 4 KiB pages are merged without
 * bridging untouched pages unless the run count exceeds `max_spans`, in which
 * case runs coalesce into per-128 KiB-block / BO bounding spans without
 * dropping any dirty page.
 */
size_t macrdna_mirror_collect_writer_spans(struct macrdna_mirror_bo *m,
                                           struct macrdna_mirror_span *out, size_t max_spans,
                                           struct macrdna_mirror_stats *stats);

/*
 * Diff-scan `host_ptr` at 4 KiB page granularity using single-read 128-bit
 * page fingerprints (lazily initialized to zero-page hashes on first scan),
 * update fingerprints for dirty pages, and emit coalesced spans into
 * `out[0..max_spans-1]`.
 */
size_t macrdna_mirror_scan_diff_spans(struct macrdna_mirror_bo *m, const void *host_ptr,
                                      struct macrdna_mirror_span *out, size_t max_spans,
                                      struct macrdna_mirror_stats *stats);

/*
 * Mark [offset, offset + length) as GPU-written for writable mirrored BOs.
 * Strict no-op for read-only-by-GPU BOs.
 */
void macrdna_mirror_mark_gpu_dirty(struct macrdna_mirror_bo *m, uint64_t offset, uint64_t length);

/*
 * Intersect and consume `gpu_dirty` strictly within [span_offset, span_offset + span_length).
 * Leaves all bits outside the requested span untouched; returns 0 on RO BOs.
 */
size_t macrdna_mirror_take_gpu_dirty_in_span(struct macrdna_mirror_bo *m, uint64_t span_offset,
                                             uint64_t span_length, struct macrdna_mirror_span *out,
                                             size_t max_spans);

/*
 * Compute a 128-bit single-read fingerprint of a 4096-byte page using hardware
 * AES rounds (ARMv8 Crypto on aarch64, AES-NI on x86_64 when supported) with a
 * portable 128-bit mixer fallback.
 */
void macrdna_mirror_page_hash_4k(const void *page, uint64_t out[2]);

/*
 * Compare two 4096-byte pages (`a` and `b`) using NEON on aarch64 or
 * SSE2 / 64-bit portable loads on other architectures. Returns true if any byte differs.
 */
bool macrdna_mirror_page_diff_4k(const void *a, const void *b);

#ifdef __cplusplus
}
#endif

#endif /* MACRDNA_MIRROR_H */
