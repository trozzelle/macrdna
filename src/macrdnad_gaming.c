/*
 * macrdna: macrdnad_gaming.c
 *
 * Pure-C11 DART/GTT budget clamping for DRM_IOCTL_AMDGPU_INFO replies.
 */
#include "macrdnad_gaming.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#define LX_FRAME_MAGIC 0x58474C4Du /* "MLGX" */
#define LX_FRAME_VERSION 1u
#define LX_FRAME_HDR_BYTES 64u
#define LX_MAX_SEGMENTS 256u
#define LX_SEG_BYTES 24u
#define LX_SEG_IN 1u
#define LX_SEG_OUT 2u
#define LX_REPLY_HDR_BYTES 24u

/* struct drm_amdgpu_info: u64 return_pointer, u32 return_size, u32 query, ... (32 B) */
#define AMDGPU_INFO_HEAD_BYTES 16u

struct lx_frame_head {
	uint32_t magic;
	uint16_t version;
	uint16_t header_bytes;
	uint32_t total_bytes;
	uint32_t cmd;
	uint64_t arg;
	uint32_t nsegs;
	uint32_t flags;
};

struct lx_seg_wire {
	uint64_t va;
	uint32_t size;
	uint32_t dir;
	uint32_t data_offset;
	uint32_t reserved;
};

_Static_assert(sizeof(struct macrdna_gaming_memory_info) == 96, "drm_amdgpu_memory_info");
_Static_assert(sizeof(struct macrdna_gaming_vram_gtt) == 24, "drm_amdgpu_info_vram_gtt");
_Static_assert(sizeof(size_t) >= sizeof(uint64_t), "slab sizes are carried in size_t");

void macrdnad_gaming_clamp_memory_info(struct macrdna_gaming_memory_info *mem,
                                       uint64_t dart_ceiling_bytes, uint64_t dart_used_bytes)
{
	if (!mem || dart_ceiling_bytes == 0ULL)
		return;

	struct macrdna_gaming_heap *gtt = &mem->gtt;
	if (gtt->total_heap_size == 0ULL || gtt->total_heap_size > dart_ceiling_bytes)
		gtt->total_heap_size = dart_ceiling_bytes;
	if (gtt->usable_heap_size > gtt->total_heap_size)
		gtt->usable_heap_size = gtt->total_heap_size;
	if (gtt->max_allocation > gtt->total_heap_size)
		gtt->max_allocation = gtt->total_heap_size;

	uint64_t usage = gtt->heap_usage;
	if (dart_used_bytes > usage)
		usage = dart_used_bytes;
	if (usage > gtt->total_heap_size)
		usage = gtt->total_heap_size;
	gtt->heap_usage = usage;
}

void macrdnad_gaming_clamp_vram_gtt(struct macrdna_gaming_vram_gtt *info,
                                    uint64_t dart_ceiling_bytes)
{
	if (!info || dart_ceiling_bytes == 0ULL)
		return;
	if (info->gtt_size > dart_ceiling_bytes)
		info->gtt_size = dart_ceiling_bytes;
}

uint64_t macrdnad_gaming_clamp_gtt_usage(uint64_t usage, uint64_t dart_ceiling_bytes,
                                         uint64_t dart_used_bytes)
{
	if (dart_ceiling_bytes == 0ULL)
		return usage;
	if (dart_used_bytes > usage)
		usage = dart_used_bytes;
	return usage > dart_ceiling_bytes ? dart_ceiling_bytes : usage;
}

/* Bytes of the AMDGPU_INFO result a query's clamp reads and writes; 0 for any other query. */
static size_t info_result_bytes(uint32_t query)
{
	switch (query) {
	case MACRDNA_AMDGPU_QUERY_MEMORY:
		return sizeof(struct macrdna_gaming_memory_info);
	case MACRDNA_AMDGPU_QUERY_VRAM_GTT:
		return sizeof(struct macrdna_gaming_vram_gtt);
	case MACRDNA_AMDGPU_QUERY_GTT_USAGE:
		return sizeof(uint64_t);
	default:
		return 0;
	}
}

static struct lx_seg_wire frame_segment(const uint8_t *frame, uint32_t index)
{
	struct lx_seg_wire seg;
	memcpy(&seg, frame + LX_FRAME_HDR_BYTES + (size_t)index * LX_SEG_BYTES, sizeof(seg));
	return seg;
}

/* Whether [va, va + size) lies inside seg; seg.size and size are bounded, so no overflow. */
static bool segment_covers(const struct lx_seg_wire *seg, uint64_t va, uint64_t size)
{
	return va >= seg->va && va - seg->va <= seg->size && size <= seg->size - (va - seg->va);
}

/* Copy size IN bytes at client address va out of the request frame. */
static bool frame_read_in(const uint8_t *frame, size_t frame_len, const struct lx_frame_head *head,
                          uint64_t va, size_t size, void *dst)
{
	for (uint32_t i = 0; i < head->nsegs; i++) {
		struct lx_seg_wire seg = frame_segment(frame, i);
		if (!(seg.dir & LX_SEG_IN) || !segment_covers(&seg, va, size))
			continue;
		size_t off = (size_t)seg.data_offset + (size_t)(va - seg.va);
		if (off > frame_len || size > frame_len - off)
			return false;
		memcpy(dst, frame + off, size);
		return true;
	}
	return false;
}

bool macrdnad_gaming_find_info_target(uint32_t cmd, const void *req_frame, size_t req_len,
                                      struct macrdnad_gaming_info_target *out)
{
	if (!out)
		return false;
	memset(out, 0, sizeof(*out));
	if (cmd != MACRDNA_DRM_IOCTL_AMDGPU_INFO || !req_frame || req_len < LX_FRAME_HDR_BYTES)
		return false;

	struct lx_frame_head head;
	memcpy(&head, req_frame, sizeof(head));
	if (head.magic != LX_FRAME_MAGIC || head.version != LX_FRAME_VERSION ||
	    head.header_bytes != LX_FRAME_HDR_BYTES || head.total_bytes != req_len ||
	    head.cmd != cmd || head.nsegs == 0u || head.nsegs > LX_MAX_SEGMENTS)
		return false;
	if ((size_t)LX_FRAME_HDR_BYTES + (size_t)head.nsegs * LX_SEG_BYTES > req_len)
		return false;

	const uint8_t *frame = (const uint8_t *)req_frame;
	uint8_t info[AMDGPU_INFO_HEAD_BYTES];
	if (!frame_read_in(frame, req_len, &head, head.arg, sizeof(info), info))
		return false;
	uint64_t return_pointer;
	uint32_t return_size, query;
	memcpy(&return_pointer, info, sizeof(return_pointer));
	memcpy(&return_size, info + 8, sizeof(return_size));
	memcpy(&query, info + 12, sizeof(query));

	size_t result_bytes = info_result_bytes(query);
	if (result_bytes == 0 || return_size < result_bytes)
		return false;

	/* The reply carries the OUT bytes of each OUT segment back to back after its header. */
	uint64_t out_offset = LX_REPLY_HDR_BYTES;
	for (uint32_t i = 0; i < head.nsegs; i++) {
		struct lx_seg_wire seg = frame_segment(frame, i);
		if (!(seg.dir & LX_SEG_OUT))
			continue;
		if (segment_covers(&seg, return_pointer, return_size)) {
			uint64_t reply_offset = out_offset + (return_pointer - seg.va);
			if (reply_offset > UINT32_MAX)
				return false;
			out->query = query;
			out->reply_offset = (uint32_t)reply_offset;
			return true;
		}
		out_offset += seg.size;
	}
	return false;
}

bool macrdnad_gaming_clamp_info_reply(const struct macrdnad_gaming_info_target *target,
                                      void *reply_frame, size_t reply_len,
                                      uint64_t dart_ceiling_bytes, uint64_t dart_used_bytes)
{
	if (!target || !reply_frame || dart_ceiling_bytes == 0ULL)
		return false;
	size_t result_bytes = info_result_bytes(target->query);
	if (result_bytes == 0 || target->reply_offset > reply_len ||
	    result_bytes > reply_len - target->reply_offset)
		return false;

	uint8_t *result = (uint8_t *)reply_frame + target->reply_offset;
	switch (target->query) {
	case MACRDNA_AMDGPU_QUERY_MEMORY: {
		struct macrdna_gaming_memory_info mem;
		memcpy(&mem, result, sizeof(mem));
		macrdnad_gaming_clamp_memory_info(&mem, dart_ceiling_bytes, dart_used_bytes);
		memcpy(result, &mem, sizeof(mem));
		break;
	}
	case MACRDNA_AMDGPU_QUERY_VRAM_GTT: {
		struct macrdna_gaming_vram_gtt info;
		memcpy(&info, result, sizeof(info));
		macrdnad_gaming_clamp_vram_gtt(&info, dart_ceiling_bytes);
		memcpy(result, &info, sizeof(info));
		break;
	}
	case MACRDNA_AMDGPU_QUERY_GTT_USAGE: {
		uint64_t usage;
		memcpy(&usage, result, sizeof(usage));
		usage = macrdnad_gaming_clamp_gtt_usage(usage, dart_ceiling_bytes, dart_used_bytes);
		memcpy(result, &usage, sizeof(usage));
		break;
	}
	default:
		return false;
	}
	return true;
}

bool macrdnad_gaming_clamp_ioctl_reply(uint32_t cmd, const void *req_frame, size_t req_len,
                                       void *reply_frame, size_t reply_len,
                                       uint64_t dart_ceiling_bytes, uint64_t dart_used_bytes)
{
	struct macrdnad_gaming_info_target target;
	if (!macrdnad_gaming_find_info_target(cmd, req_frame, req_len, &target))
		return false;
	return macrdnad_gaming_clamp_info_reply(&target, reply_frame, reply_len, dart_ceiling_bytes,
	                                        dart_used_bytes);
}

bool macrdnad_gaming_resolve_pool(size_t slab_count, size_t max_slab_count, size_t slab_size_bytes,
                                  struct macrdnad_gaming_pool_geometry *out)
{
	if (!out)
		return false;

	size_t initial = slab_count ? slab_count : 4u;
	if (initial > MACRDNA_SLAB_MAX_SLABS)
		initial = MACRDNA_SLAB_MAX_SLABS;
	size_t max_slabs = max_slab_count ? max_slab_count : initial;
	if (max_slabs < initial)
		max_slabs = initial;
	if (max_slabs > MACRDNA_SLAB_MAX_SLABS)
		max_slabs = MACRDNA_SLAB_MAX_SLABS;

	uint64_t slab_size = slab_size_bytes ? (uint64_t)slab_size_bytes : (64ULL << 20);
	if (slab_size > UINT64_MAX - (MACRDNA_SLAB_PAGE_SIZE - 1ULL))
		return false;
	slab_size = (slab_size + MACRDNA_SLAB_PAGE_SIZE - 1ULL) & ~(MACRDNA_SLAB_PAGE_SIZE - 1ULL);
	if (slab_size < 2ULL * MACRDNA_SLAB_PAGE_SIZE)
		slab_size = 2ULL * MACRDNA_SLAB_PAGE_SIZE;
	if (slab_size > UINT64_MAX / max_slabs)
		return false;

	out->initial_slabs = initial;
	out->max_slabs = max_slabs;
	out->slab_size_bytes = (size_t)slab_size;
	out->ceiling_bytes = slab_size * max_slabs;
	return true;
}

bool macrdnad_gaming_parse_mib(const char *text, size_t *bytes_out)
{
	if (!text || !bytes_out || text[0] < '0' || text[0] > '9')
		return false;
	char *end = NULL;
	errno = 0;
	unsigned long long mib = strtoull(text, &end, 0);
	if (errno != 0 || end == text || *end != '\0' || mib > (SIZE_MAX >> 20))
		return false;
	*bytes_out = (size_t)mib << 20;
	return true;
}
