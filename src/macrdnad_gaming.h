/*
 * macrdna: macrdnad_gaming.h
 *
 * Pure-C11 helpers for gaming-oriented DART/GTT budget reporting and
 * AMDGPU_INFO_MEMORY reply clamping so Vulkan clients (RADV, DXVK,
 * vkd3d-proton) see the true Apple Silicon DART-backed GTT ceiling.
 */
#ifndef MACRDNA_MACRDNAD_GAMING_H
#define MACRDNA_MACRDNAD_GAMING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Safe ceiling below Apple Silicon's ~2,047 MiB per-client DART IOVA window. */
#define MACRDNA_DART_SAFE_CEILING_BYTES   (1792ULL << 20)
#define MACRDNA_GAMING_SLAB_COUNT         4u
#define MACRDNA_GAMING_MAX_SLAB_COUNT     12u
#define MACRDNA_GAMING_SLAB_SIZE_BYTES    (128ULL << 20) /* 1,536 MiB ceiling */

/* Linux UAPI DRM_IOCTL_AMDGPU_INFO = _IOW('d', 0x45, struct drm_amdgpu_info [32 B]) */
#define MACRDNA_DRM_IOCTL_AMDGPU_INFO     0x40206445u
#define MACRDNA_AMDGPU_QUERY_MEMORY       0x19u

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

/*
 * Clamp GTT heap sizes in an AMDGPU_INFO_MEMORY struct to the daemon's real
 * DART slab pool ceiling and report live DART usage.
 */
void macrdnad_gaming_clamp_memory_info(struct macrdna_gaming_memory_info *mem,
				       uint64_t dart_ceiling_bytes,
				       uint64_t dart_used_bytes);

bool macrdnad_gaming_is_amdgpu_mem_info_req(uint32_t cmd,
					    const void *req_frame,
					    size_t req_len);

/*
 * Inspect a completed MACRDNA_OP_LX_IOCTL request/reply frame pair. When
 * cmd == DRM_IOCTL_AMDGPU_INFO and query == AMDGPU_INFO_MEMORY, clamp the
 * reply's GTT heap in-place. Returns true if clamped, false otherwise.
 */
bool macrdnad_gaming_clamp_ioctl_reply(uint32_t cmd,
				       const void *req_frame,
				       size_t req_len,
				       void *reply_frame,
				       size_t reply_len,
				       uint64_t dart_ceiling_bytes,
				       uint64_t dart_used_bytes);

#ifdef __cplusplus
}
#endif

#endif /* MACRDNA_MACRDNAD_GAMING_H */
