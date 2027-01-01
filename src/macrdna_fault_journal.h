/*
 * macrdna: macrdna_fault_journal.h
 *
 * Pure-C11 per-client GPU VM VA mapping/unmapping and CS submission journal
 * with safe MLGX request/reply decoders for PASID-based VM fault attribution.
 *
 * Zero mac_linuxgpu, DRM, or TinyGPU header dependencies.
 */
#ifndef MACRDNA_FAULT_JOURNAL_H
#define MACRDNA_FAULT_JOURNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MACRDNA_FAULT_VA_RING_CAP 256u
#define MACRDNA_FAULT_CS_RING_CAP 64u
#define MACRDNA_FAULT_NEAR_BYTES 65536ULL

/* Linux UAPI ioctl numbers and AMDGPU_VA_OP_* constants (pinned in tests). */
#define MACRDNA_DRM_IOCTL_AMDGPU_GEM_VA 0x40406448u
#define MACRDNA_DRM_IOCTL_AMDGPU_CS_CMD 0xc0186444u

#define MACRDNA_VA_OP_MAP 1u
#define MACRDNA_VA_OP_UNMAP 2u
#define MACRDNA_VA_OP_CLEAR 3u
#define MACRDNA_VA_OP_REPLACE 4u

enum macrdna_va_verdict {
	MACRDNA_VA_UNMAPPED = 0,
	MACRDNA_VA_MAPPED = 1,
	MACRDNA_VA_RECENTLY_UNMAPPED = 2,
	MACRDNA_VA_NEAR_MAPPING = 3,
};

struct macrdna_fault_event {
	uint64_t va;
	uint64_t size;
	uint64_t seq;
	uint64_t timestamp_ns;
	bool is_map;
};

struct macrdna_fault_cs_event {
	uint32_t ctx_id;
	uint32_t ip_type;
	uint64_t seq;
	uint64_t timestamp_ns;
};

struct macrdna_fault_journal;

struct macrdna_fault_journal *macrdna_fault_journal_create(void);
void macrdna_fault_journal_destroy(struct macrdna_fault_journal *j);

void macrdna_fault_journal_set_pasid(struct macrdna_fault_journal *j, uint32_t pasid);
uint32_t macrdna_fault_journal_get_pasid(const struct macrdna_fault_journal *j);

void macrdna_fault_journal_record_va(struct macrdna_fault_journal *j, uint64_t va, uint64_t size,
                                     bool is_map);
void macrdna_fault_journal_record_cs(struct macrdna_fault_journal *j, uint32_t ctx_id,
                                     uint32_t ip_type, uint64_t seq);

enum macrdna_va_verdict macrdna_fault_journal_lookup(struct macrdna_fault_journal *j, uint64_t addr,
                                                     char *summary_out, size_t summary_cap);

const char *macrdna_va_verdict_name(enum macrdna_va_verdict verdict);

struct macrdna_fault_gem_va_info {
	uint64_t va_address;
	uint64_t map_size;
	uint32_t operation;
};

struct macrdna_fault_cs_info {
	uint32_t ctx_id;
	uint32_t ip_type; /* AMDGPU_HW_IP_* from first IB chunk, or UINT32_MAX if unknown */
	uint32_t reply_offset;
	bool has_reply_offset;
};

/*
 * Decode DRM_IOCTL_AMDGPU_GEM_VA fields from an MLGX request frame.
 * Returns true if cmd == MACRDNA_DRM_IOCTL_AMDGPU_GEM_VA and the frame is
 * valid and contains the full 64-byte drm_amdgpu_gem_va IN payload at arg.
 */
bool macrdna_fault_decode_gem_va(uint32_t cmd, const void *req_frame, size_t req_len,
                                 struct macrdna_fault_gem_va_info *out);

/*
 * Map AMDGPU_VA_OP_* to is_map (true for MAP/REPLACE, false for UNMAP/CLEAR).
 * Returns false for any unknown operation value.
 */
bool macrdna_fault_va_op_is_map(uint32_t operation, bool *is_map_out);

/*
 * Decode DRM_IOCTL_AMDGPU_CS fields (ctx_id, best-effort first IB ip_type,
 * and OUT reply offset for drm_amdgpu_cs_out.handle) from an MLGX request
 * frame. Returns true if cmd == MACRDNA_DRM_IOCTL_AMDGPU_CS_CMD and the frame
 * is valid and contains the 24-byte drm_amdgpu_cs_in IN payload at arg.
 */
bool macrdna_fault_decode_cs(uint32_t cmd, const void *req_frame, size_t req_len,
                             struct macrdna_fault_cs_info *out);

/*
 * Extract drm_amdgpu_cs_out.handle from a completed MLGR reply frame using
 * the reply_offset found by macrdna_fault_decode_cs(). Returns 0 if
 * unavailable or malformed.
 */
uint64_t macrdna_fault_decode_cs_reply_seq(const struct macrdna_fault_cs_info *cs_info,
                                           const void *reply_frame, size_t reply_len);

#ifdef __cplusplus
}
#endif

#endif /* MACRDNA_FAULT_JOURNAL_H */
