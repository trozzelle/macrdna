/*
 * macrdna: macrdnad_gaming.c
 *
 * Pure-C11 DART/GTT budget clamping for DRM_IOCTL_AMDGPU_INFO replies.
 */
#include "macrdnad_gaming.h"

#include <string.h>

#define LX_FRAME_MAGIC       0x58474C4Du /* "MLGX" */
#define LX_FRAME_HDR_BYTES   64u
#define LX_SEG_BYTES         24u
#define LX_SEG_IN            1u
#define LX_REPLY_HDR_BYTES   24u
#define AMDGPU_INFO_REQ_SIZE 32u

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

void macrdnad_gaming_clamp_memory_info(struct macrdna_gaming_memory_info *mem,
				       uint64_t dart_ceiling_bytes,
				       uint64_t dart_used_bytes)
{
	if (!mem || dart_ceiling_bytes == 0ULL)
		return;

	if (mem->gtt.total_heap_size == 0ULL || mem->gtt.total_heap_size > dart_ceiling_bytes)
		mem->gtt.total_heap_size = dart_ceiling_bytes;
	if (mem->gtt.usable_heap_size == 0ULL || mem->gtt.usable_heap_size > dart_ceiling_bytes)
		mem->gtt.usable_heap_size = dart_ceiling_bytes;
	if (mem->gtt.max_allocation == 0ULL || mem->gtt.max_allocation > dart_ceiling_bytes)
		mem->gtt.max_allocation = dart_ceiling_bytes;

	uint64_t usage = mem->gtt.heap_usage;
	if (dart_used_bytes > usage)
		usage = dart_used_bytes;
	if (usage > dart_ceiling_bytes)
		usage = dart_ceiling_bytes;
	mem->gtt.heap_usage = usage;
}

bool macrdnad_gaming_is_amdgpu_mem_info_req(uint32_t cmd,
					    const void *req_frame,
					    size_t req_len)
{
	if (cmd != MACRDNA_DRM_IOCTL_AMDGPU_INFO || !req_frame || req_len < LX_FRAME_HDR_BYTES)
		return false;

	struct lx_frame_head fh;
	memcpy(&fh, req_frame, sizeof(fh));
	if (fh.magic != LX_FRAME_MAGIC || fh.header_bytes != LX_FRAME_HDR_BYTES ||
	    fh.nsegs == 0u || fh.nsegs > 64u)
		return false;

	size_t seg_table_end = (size_t)LX_FRAME_HDR_BYTES + (size_t)fh.nsegs * LX_SEG_BYTES;
	if (seg_table_end > req_len)
		return false;

	const uint8_t *base = (const uint8_t *)req_frame;
	for (uint32_t i = 0; i < fh.nsegs; i++) {
		struct lx_seg_wire seg;
		memcpy(&seg, base + LX_FRAME_HDR_BYTES + (size_t)i * LX_SEG_BYTES, sizeof(seg));
		if ((seg.dir & LX_SEG_IN) && seg.va == fh.arg && seg.size >= AMDGPU_INFO_REQ_SIZE) {
			if ((size_t)seg.data_offset <= req_len &&
			    req_len - (size_t)seg.data_offset >= AMDGPU_INFO_REQ_SIZE) {
				uint32_t query = 0u;
				memcpy(&query, base + seg.data_offset + 12u, sizeof(query));
				return query == MACRDNA_AMDGPU_QUERY_MEMORY;
			}
		}
	}
	return false;
}

bool macrdnad_gaming_clamp_ioctl_reply(uint32_t cmd,
				       const void *req_frame,
				       size_t req_len,
				       void *reply_frame,
				       size_t reply_len,
				       uint64_t dart_ceiling_bytes,
				       uint64_t dart_used_bytes)
{
	if (dart_ceiling_bytes == 0ULL || !reply_frame ||
	    reply_len < LX_REPLY_HDR_BYTES + sizeof(struct macrdna_gaming_memory_info))
		return false;
	if (!macrdnad_gaming_is_amdgpu_mem_info_req(cmd, req_frame, req_len))
		return false;

	uint8_t *out_bytes = (uint8_t *)reply_frame + LX_REPLY_HDR_BYTES;
	struct macrdna_gaming_memory_info mem;
	memcpy(&mem, out_bytes, sizeof(mem));
	macrdnad_gaming_clamp_memory_info(&mem, dart_ceiling_bytes, dart_used_bytes);
	memcpy(out_bytes, &mem, sizeof(mem));
	return true;
}
