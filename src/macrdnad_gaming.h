/*
 * macrdna: macrdnad_gaming.h
 *
 * Pure-C11 helpers for gaming-oriented DART/GTT budget reporting and
 * AMDGPU_INFO reply clamping so Vulkan clients (RADV, DXVK, vkd3d-proton)
 * see the true Apple Silicon DART-backed GTT ceiling.
 */
#ifndef MACRDNA_MACRDNAD_GAMING_H
#define MACRDNA_MACRDNAD_GAMING_H

#include "macrdna_slab_pool.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Safe ceiling below Apple Silicon's ~2,047 MiB per-client DART IOVA window. */
#define MACRDNA_DART_SAFE_CEILING_BYTES (1792ULL << 20)
#define MACRDNA_GAMING_SLAB_COUNT 4u
#define MACRDNA_GAMING_MAX_SLAB_COUNT 12u
#define MACRDNA_GAMING_SLAB_SIZE_BYTES (128ULL << 20) /* 1,536 MiB ceiling */

/* Linux UAPI DRM_IOCTL_AMDGPU_INFO = _IOW('d', 0x45, struct drm_amdgpu_info [32 B]) */
#define MACRDNA_DRM_IOCTL_AMDGPU_INFO 0x40206445u

/* AMDGPU_INFO query IDs whose replies describe GTT and are clamped. */
#define MACRDNA_AMDGPU_QUERY_GTT_USAGE 0x11u
#define MACRDNA_AMDGPU_QUERY_VRAM_GTT 0x14u
#define MACRDNA_AMDGPU_QUERY_MEMORY 0x19u

/* struct drm_amdgpu_heap_info / struct drm_amdgpu_memory_info (AMDGPU_INFO_MEMORY) */
struct macrdna_gaming_heap {
	uint64_t total_heap_size;
	uint64_t usable_heap_size;
	uint64_t heap_usage;
	uint64_t max_allocation;
};

struct macrdna_gaming_memory_info {
	struct macrdna_gaming_heap vram;
	struct macrdna_gaming_heap cpu_accessible_vram;
	struct macrdna_gaming_heap gtt;
};

/* struct drm_amdgpu_info_vram_gtt (AMDGPU_INFO_VRAM_GTT) */
struct macrdna_gaming_vram_gtt {
	uint64_t vram_size;
	uint64_t vram_cpu_accessible_size;
	uint64_t gtt_size;
};

/*
 * Clamp the GTT heap of an AMDGPU_INFO_MEMORY result to the daemon's real
 * DART slab pool ceiling and report live DART usage. total_heap_size is capped
 * at the ceiling (a zero total becomes the ceiling); usable_heap_size and
 * max_allocation are only ever lowered, to at most the clamped total, so a
 * zero stays zero; heap_usage becomes max(reported, dart_used_bytes) capped at
 * the clamped total.
 */
void macrdnad_gaming_clamp_memory_info(struct macrdna_gaming_memory_info *mem,
                                       uint64_t dart_ceiling_bytes, uint64_t dart_used_bytes);

/* AMDGPU_INFO_VRAM_GTT: cap gtt_size at the ceiling. */
void macrdnad_gaming_clamp_vram_gtt(struct macrdna_gaming_vram_gtt *info,
                                    uint64_t dart_ceiling_bytes);

/* AMDGPU_INFO_GTT_USAGE: min(max(usage, dart_used_bytes), dart_ceiling_bytes). */
uint64_t macrdnad_gaming_clamp_gtt_usage(uint64_t usage, uint64_t dart_ceiling_bytes,
                                         uint64_t dart_used_bytes);

/*
 * Where the clamp-eligible result of one DRM_IOCTL_AMDGPU_INFO call sits in
 * its reply frame. Found once from the request frame, it lets the asynchronous
 * completion clamp the reply without the request: query is 0 when the call
 * carries nothing to clamp.
 */
struct macrdnad_gaming_info_target {
	uint32_t query;        /* MACRDNA_AMDGPU_QUERY_*, or 0 */
	uint32_t reply_offset; /* result offset in the reply frame, header included */
};

/*
 * Parse a request frame (a struct mlg_lx_frame, its segment table and IN
 * payload). For DRM_IOCTL_AMDGPU_INFO with query AMDGPU_INFO_MEMORY
 * (return_size >= 96), AMDGPU_INFO_VRAM_GTT (>= 24) or AMDGPU_INFO_GTT_USAGE
 * (>= 8), read (query, return_pointer, return_size) from the argument block,
 * locate the OUT segment that holds return_pointer, and set *out to the
 * result's offset in the reply: the reply header plus the sizes of the OUT
 * segments before it, plus the offset inside its segment. Returns true when a
 * target was found; otherwise false with *out zeroed.
 */
bool macrdnad_gaming_find_info_target(uint32_t cmd, const void *req_frame, size_t req_len,
                                      struct macrdnad_gaming_info_target *out);

/*
 * Clamp the result at target->reply_offset in a completed reply frame in
 * place. Returns true if a result was clamped; false when there is nothing
 * to clamp or the reply is too short to hold the result.
 */
bool macrdnad_gaming_clamp_info_reply(const struct macrdnad_gaming_info_target *target,
                                      void *reply_frame, size_t reply_len,
                                      uint64_t dart_ceiling_bytes, uint64_t dart_used_bytes);

/*
 * Inspect a completed MACRDNA_OP_LX_IOCTL request/reply frame pair: find the
 * target in the request, then clamp the reply with it. Returns true if
 * clamped, false otherwise.
 */
bool macrdnad_gaming_clamp_ioctl_reply(uint32_t cmd, const void *req_frame, size_t req_len,
                                       void *reply_frame, size_t reply_len,
                                       uint64_t dart_ceiling_bytes, uint64_t dart_used_bytes);

/* The DART slab pool as macrdna_bridge_open() and macrdna_slab_pool_create() build it. */
struct macrdnad_gaming_pool_geometry {
	size_t initial_slabs;
	size_t max_slabs;
	size_t slab_size_bytes;
	uint64_t ceiling_bytes; /* max_slabs * slab_size_bytes */
};

/*
 * Resolve a requested slab pool configuration to what the pool really uses:
 * slab_count 0 means 4 and is capped at MACRDNA_SLAB_MAX_SLABS; max_slab_count
 * 0 means slab_count, is raised to at least slab_count and capped at
 * MACRDNA_SLAB_MAX_SLABS; slab_size_bytes 0 means 64 MiB, is rounded up to
 * MACRDNA_SLAB_PAGE_SIZE and is at least two pages. Returns false, leaving
 * *out untouched, when the rounded slab size or the ceiling does not fit in
 * 64 bits.
 */
bool macrdnad_gaming_resolve_pool(size_t slab_count, size_t max_slab_count, size_t slab_size_bytes,
                                  struct macrdnad_gaming_pool_geometry *out);

/*
 * Parse a --slab-mib style size: an unsigned integer (decimal, 0x hex or 0
 * octal) in MiB. On success *bytes_out is the size in bytes. Rejects empty or
 * trailing-garbage text, a sign, and values whose byte count overflows size_t.
 */
bool macrdnad_gaming_parse_mib(const char *text, size_t *bytes_out);

#ifdef __cplusplus
}
#endif

#endif /* MACRDNA_MACRDNAD_GAMING_H */
