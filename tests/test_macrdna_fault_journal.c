/*
 * Offline ASan/UBSan test suite for macrdna_fault_journal:
 *   - Linux UAPI ioctl number & struct layout pins
 *   - VA verdict classification (MAPPED, RECENTLY_UNMAPPED, NEAR_MAPPING, UNMAPPED)
 *   - Partial unmap, replace, and 64 KiB boundary & UINT64_MAX/0 overflow safety
 *   - Bounded 256 VA / 64 CS ring wraparound and concise single-line summaries
 *   - Safe MLGX/MLGR GEM_VA and AMDGPU_CS decoders (valid, unaligned, truncated, malformed)
 */
#include "macrdna_fault_journal.h"
#include "mlg_uapi.h"

#include <rt/lx_abi.h>

#include <assert.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c)                                                                                   \
	do {                                                                                       \
		if (!(c)) {                                                                        \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c);      \
			abort();                                                                   \
		}                                                                                  \
	} while (0)

_Static_assert(DRM_IOCTL_AMDGPU_GEM_VA == MACRDNA_DRM_IOCTL_AMDGPU_GEM_VA,
               "DRM_IOCTL_AMDGPU_GEM_VA");
_Static_assert(DRM_IOCTL_AMDGPU_CS == MACRDNA_DRM_IOCTL_AMDGPU_CS_CMD, "DRM_IOCTL_AMDGPU_CS");
_Static_assert(AMDGPU_VA_OP_MAP == MACRDNA_VA_OP_MAP, "AMDGPU_VA_OP_MAP");
_Static_assert(AMDGPU_VA_OP_UNMAP == MACRDNA_VA_OP_UNMAP, "AMDGPU_VA_OP_UNMAP");
_Static_assert(AMDGPU_VA_OP_CLEAR == MACRDNA_VA_OP_CLEAR, "AMDGPU_VA_OP_CLEAR");
_Static_assert(AMDGPU_VA_OP_REPLACE == MACRDNA_VA_OP_REPLACE, "AMDGPU_VA_OP_REPLACE");
_Static_assert(sizeof(struct drm_amdgpu_gem_va) == 64, "drm_amdgpu_gem_va size");
_Static_assert(offsetof(struct drm_amdgpu_gem_va, operation) == 8, "gem_va.operation");
_Static_assert(offsetof(struct drm_amdgpu_gem_va, va_address) == 16, "gem_va.va_address");
_Static_assert(offsetof(struct drm_amdgpu_gem_va, map_size) == 32, "gem_va.map_size");
_Static_assert(sizeof(struct drm_amdgpu_cs_in) == 24, "drm_amdgpu_cs_in size");
_Static_assert(offsetof(struct drm_amdgpu_cs_in, ctx_id) == 0, "cs_in.ctx_id");
_Static_assert(offsetof(struct drm_amdgpu_cs_in, num_chunks) == 8, "cs_in.num_chunks");
_Static_assert(offsetof(struct drm_amdgpu_cs_in, chunks) == 16, "cs_in.chunks");
_Static_assert(sizeof(struct drm_amdgpu_cs_out) == 8, "drm_amdgpu_cs_out size");
_Static_assert(sizeof(struct drm_amdgpu_cs_chunk) == 16, "drm_amdgpu_cs_chunk size");
_Static_assert(AMDGPU_CHUNK_ID_IB == 1, "AMDGPU_CHUNK_ID_IB");
_Static_assert(offsetof(struct drm_amdgpu_cs_chunk_ib, ip_type) == 20, "cs_chunk_ib.ip_type");

static void test_verdict_classification(void)
{
	char summary[512];
	CHECK(macrdna_fault_journal_lookup(NULL, 0x1000ULL, summary, sizeof(summary)) ==
	      MACRDNA_VA_UNMAPPED);
	CHECK(strstr(summary, "verdict=unmapped") != NULL);

	struct macrdna_fault_journal *j = macrdna_fault_journal_create();
	CHECK(j != NULL);
	CHECK(macrdna_fault_journal_get_pasid(j) == 0u);
	macrdna_fault_journal_set_pasid(j, 42u);
	CHECK(macrdna_fault_journal_get_pasid(j) == 42u);

	/* Empty journal */
	CHECK(macrdna_fault_journal_lookup(j, 0x100000ULL, summary, sizeof(summary)) ==
	      MACRDNA_VA_UNMAPPED);

	/* Map [0x1000000, 0x1004000) */
	macrdna_fault_journal_record_va(j, 0x1000000ULL, 0x4000ULL, true);
	CHECK(macrdna_fault_journal_lookup(j, 0x1000000ULL, summary, sizeof(summary)) ==
	      MACRDNA_VA_MAPPED);
	CHECK(strstr(summary, "verdict=mapped") != NULL);
	CHECK(macrdna_fault_journal_lookup(j, 0x1003FFFULL, summary, sizeof(summary)) ==
	      MACRDNA_VA_MAPPED);

	/* Near mapping boundaries: within 64 KiB before and after */
	CHECK(macrdna_fault_journal_lookup(j, 0x1000000ULL - 65536ULL, summary, sizeof(summary)) ==
	      MACRDNA_VA_NEAR_MAPPING);
	CHECK(strstr(summary, "verdict=near_mapping") != NULL);
	CHECK(strstr(summary, "dist=65536") != NULL);
	CHECK(macrdna_fault_journal_lookup(j, 0x1000000ULL - 65537ULL, summary, sizeof(summary)) ==
	      MACRDNA_VA_UNMAPPED);

	CHECK(macrdna_fault_journal_lookup(j, 0x1004000ULL, summary, sizeof(summary)) ==
	      MACRDNA_VA_NEAR_MAPPING);
	CHECK(strstr(summary, "dist=0") != NULL);
	CHECK(macrdna_fault_journal_lookup(j, 0x1004000ULL + 65536ULL, summary, sizeof(summary)) ==
	      MACRDNA_VA_NEAR_MAPPING);
	CHECK(strstr(summary, "dist=65536") != NULL);
	CHECK(macrdna_fault_journal_lookup(j, 0x1004000ULL + 65537ULL, summary, sizeof(summary)) ==
	      MACRDNA_VA_UNMAPPED);

	/* Unmap completely: covered addresses become RECENTLY_UNMAPPED; neighbors become UNMAPPED */
	macrdna_fault_journal_record_va(j, 0x1000000ULL, 0x4000ULL, false);
	CHECK(macrdna_fault_journal_lookup(j, 0x1001000ULL, summary, sizeof(summary)) ==
	      MACRDNA_VA_RECENTLY_UNMAPPED);
	CHECK(strstr(summary, "verdict=recently_unmapped") != NULL);
	CHECK(macrdna_fault_journal_lookup(j, 0x1004000ULL, summary, sizeof(summary)) ==
	      MACRDNA_VA_UNMAPPED);
	CHECK(macrdna_fault_journal_lookup(j, 0x1000000ULL - 4096ULL, summary, sizeof(summary)) ==
	      MACRDNA_VA_UNMAPPED);

	/* Partial unmap splitting a range in three; summary reports clipped sub-intervals */
	macrdna_fault_journal_record_va(j, 0x2000000ULL, 0x30000ULL, true);
	macrdna_fault_journal_record_va(j, 0x2010000ULL, 0x10000ULL, false);
	CHECK(macrdna_fault_journal_lookup(j, 0x2005000ULL, summary, sizeof(summary)) ==
	      MACRDNA_VA_MAPPED);
	CHECK(strstr(summary, "range=[0x2000000,0x2010000)") != NULL);
	CHECK(macrdna_fault_journal_lookup(j, 0x2015000ULL, NULL, 0u) ==
	      MACRDNA_VA_RECENTLY_UNMAPPED);
	CHECK(macrdna_fault_journal_lookup(j, 0x2025000ULL, summary, sizeof(summary)) ==
	      MACRDNA_VA_MAPPED);
	CHECK(strstr(summary, "range=[0x2020000,0x2030000)") != NULL);

	/* AMDGPU_VA_OP_UNMAP with map_size == 0 resolves size from active mapping at va */
	macrdna_fault_journal_record_va(j, 0x4000000ULL, 0x8000ULL, true);
	macrdna_fault_journal_record_va(j, 0x4000000ULL, 0ULL, false);
	CHECK(macrdna_fault_journal_lookup(j, 0x4004000ULL, summary, sizeof(summary)) ==
	      MACRDNA_VA_RECENTLY_UNMAPPED);
	CHECK(strstr(summary, "range=[0x4000000,0x4008000)") != NULL);
	/* Zero-size MAP or UNMAP of unknown VA must be ignored without corrupting state */
	macrdna_fault_journal_record_va(j, 0x4100000ULL, 0ULL, true);
	macrdna_fault_journal_record_va(j, 0x4200000ULL, 0ULL, false);
	CHECK(macrdna_fault_journal_lookup(j, 0x4100000ULL, NULL, 0u) == MACRDNA_VA_UNMAPPED);
	CHECK(macrdna_fault_journal_lookup(j, 0x4200000ULL, NULL, 0u) == MACRDNA_VA_UNMAPPED);

	/* Partial unmap of upper half must shrink active range edge for NEAR_MAPPING */
	macrdna_fault_journal_record_va(j, 0x3000000ULL, 0x40000ULL, true);
	macrdna_fault_journal_record_va(j, 0x3010000ULL, 0x30000ULL, false);
	/* 0x3041000 is 4 KiB past old end (0x3040000), but 0x31000 (200 KiB) past active end */
	CHECK(macrdna_fault_journal_lookup(j, 0x3041000ULL, NULL, 0u) == MACRDNA_VA_UNMAPPED);
	/* Replace / remap over unmapped sub-range */
	macrdna_fault_journal_record_va(j, 0x3010000ULL, 0x10000ULL, true);
	CHECK(macrdna_fault_journal_lookup(j, 0x3015000ULL, NULL, 0u) == MACRDNA_VA_MAPPED);

	macrdna_fault_journal_destroy(j);
	printf("[PASS] verdict_classification\n");
}

static void test_overflow_edges(void)
{
	struct macrdna_fault_journal *j = macrdna_fault_journal_create();
	CHECK(j != NULL);

	/* addr == 0 and UINT64_MAX on empty journal */
	CHECK(macrdna_fault_journal_lookup(j, 0ULL, NULL, 0u) == MACRDNA_VA_UNMAPPED);
	CHECK(macrdna_fault_journal_lookup(j, UINT64_MAX, NULL, 0u) == MACRDNA_VA_UNMAPPED);

	/* Active mapping at [65536, 65536 + 4096) -> addr=0 is within 64 KiB */
	macrdna_fault_journal_record_va(j, 65536ULL, 4096ULL, true);
	CHECK(macrdna_fault_journal_lookup(j, 0ULL, NULL, 0u) == MACRDNA_VA_NEAR_MAPPING);
	macrdna_fault_journal_record_va(j, 65536ULL, 4096ULL, false);
	CHECK(macrdna_fault_journal_lookup(j, 0ULL, NULL, 0u) == MACRDNA_VA_UNMAPPED);

	/* Active mapping just below UINT64_MAX: [UINT64_MAX - 0x1000, 0x1000) ends at UINT64_MAX */
	uint64_t hi_base = UINT64_MAX - 0x1000ULL;
	macrdna_fault_journal_record_va(j, hi_base, 0x1000ULL, true);
	CHECK(macrdna_fault_journal_lookup(j, hi_base, NULL, 0u) == MACRDNA_VA_MAPPED);
	CHECK(macrdna_fault_journal_lookup(j, UINT64_MAX - 1ULL, NULL, 0u) == MACRDNA_VA_MAPPED);
	CHECK(macrdna_fault_journal_lookup(j, UINT64_MAX, NULL, 0u) == MACRDNA_VA_NEAR_MAPPING);

	/* Mapping that includes UINT64_MAX itself: [UINT64_MAX - 0xfff, 0x1000) */
	char summary[256];
	macrdna_fault_journal_record_va(j, UINT64_MAX - 0xfffULL, 0x1000ULL, true);
	CHECK(macrdna_fault_journal_lookup(j, UINT64_MAX, summary, sizeof(summary)) ==
	      MACRDNA_VA_MAPPED);
	CHECK(strchr(summary, '\n') == NULL);

	macrdna_fault_journal_destroy(j);
	printf("[PASS] overflow_edges\n");
}

static void test_ring_wraparound_and_cs_summary(void)
{
	struct macrdna_fault_journal *j = macrdna_fault_journal_create();
	CHECK(j != NULL);

	/* Push 300 VA events (capacity 256): first 44 are evicted. */
	for (uint32_t i = 0; i < 300u; i++) {
		uint64_t va = 0x10000000ULL + (uint64_t)i * 0x100000ULL;
		macrdna_fault_journal_record_va(j, va, 0x1000ULL, true);
	}
	CHECK(macrdna_fault_journal_lookup(j, 0x10000000ULL, NULL, 0u) == MACRDNA_VA_UNMAPPED);
	CHECK(macrdna_fault_journal_lookup(j, 0x10000000ULL + 43ULL * 0x100000ULL, NULL, 0u) ==
	      MACRDNA_VA_UNMAPPED);
	CHECK(macrdna_fault_journal_lookup(j, 0x10000000ULL + 44ULL * 0x100000ULL, NULL, 0u) ==
	      MACRDNA_VA_MAPPED);
	CHECK(macrdna_fault_journal_lookup(j, 0x10000000ULL + 299ULL * 0x100000ULL, NULL, 0u) ==
	      MACRDNA_VA_MAPPED);

	/* Push 100 CS events (capacity 64); summary shows up to 3 most recent (newest first). */
	for (uint32_t i = 0; i < 100u; i++) {
		macrdna_fault_journal_record_cs(j, 10u + i, i % 3u, 1000ULL + i);
	}
	char summary[512];
	CHECK(macrdna_fault_journal_lookup(j, 0x10000000ULL + 299ULL * 0x100000ULL, summary,
	                                   sizeof(summary)) == MACRDNA_VA_MAPPED);
	CHECK(strchr(summary, '\n') == NULL);
	CHECK(strstr(summary, "seq=1099") != NULL);
	CHECK(strstr(summary, "seq=1098") != NULL);
	CHECK(strstr(summary, "seq=1097") != NULL);
	CHECK(strstr(summary, "seq=1096") == NULL);

	/* Tiny summary buffer must stay NUL-terminated without OOB */
	char tiny[8];
	CHECK(macrdna_fault_journal_lookup(j, 0x10000000ULL + 299ULL * 0x100000ULL, tiny,
	                                   sizeof(tiny)) == MACRDNA_VA_MAPPED);
	CHECK(tiny[sizeof(tiny) - 1] == '\0');

	macrdna_fault_journal_destroy(j);
	printf("[PASS] ring_wraparound_and_cs_summary\n");
}

static size_t build_gem_va_frame(uint8_t *buf, size_t cap, uint32_t cmd, uint32_t op, uint64_t va,
                                 uint64_t size, size_t data_off, uint32_t seg_dir)
{
	struct drm_amdgpu_gem_va gva;
	memset(&gva, 0, sizeof(gva));
	gva.handle = 7u;
	gva.operation = op;
	gva.va_address = va;
	gva.map_size = size;

	const uint64_t arg_va = 0x700000001000ULL;
	size_t total = data_off + sizeof(gva);
	CHECK(total <= cap);
	memset(buf, 0, total);

	struct mlg_lx_frame hdr = {
		.magic = MLG_LX_FRAME_MAGIC,
		.version = MLG_LX_VERSION,
		.header_bytes = sizeof(struct mlg_lx_frame),
		.total_bytes = (uint32_t)total,
		.cmd = cmd,
		.arg = arg_va,
		.nsegs = 1u,
	};
	struct mlg_lx_segment seg = {
		.va = arg_va,
		.size = (uint32_t)sizeof(gva),
		.dir = seg_dir,
		.data_offset = (uint32_t)data_off,
	};
	memcpy(buf, &hdr, sizeof(hdr));
	memcpy(buf + sizeof(hdr), &seg, sizeof(seg));
	memcpy(buf + data_off, &gva, sizeof(gva));
	return total;
}

static void test_mlgx_gem_va_decoder(void)
{
	uint8_t raw[512];
	struct macrdna_fault_gem_va_info info;

	/* Valid aligned and unaligned (+3 offset, unaligned data_offset 91) */
	uint8_t *unaligned = raw + 3;
	size_t len = build_gem_va_frame(
		unaligned, sizeof(raw) - 3, DRM_IOCTL_AMDGPU_GEM_VA, AMDGPU_VA_OP_MAP,
		0x8000000000ULL, 0x20000ULL,
		sizeof(struct mlg_lx_frame) + sizeof(struct mlg_lx_segment) + 3, MLG_LX_SEG_IN);
	CHECK(macrdna_fault_decode_gem_va(DRM_IOCTL_AMDGPU_GEM_VA, unaligned, len, &info));
	CHECK(info.operation == AMDGPU_VA_OP_MAP);
	CHECK(info.va_address == 0x8000000000ULL);
	CHECK(info.map_size == 0x20000ULL);

	bool is_map = false;
	CHECK(macrdna_fault_va_op_is_map(AMDGPU_VA_OP_MAP, &is_map) && is_map);
	CHECK(macrdna_fault_va_op_is_map(AMDGPU_VA_OP_REPLACE, &is_map) && is_map);
	CHECK(macrdna_fault_va_op_is_map(AMDGPU_VA_OP_UNMAP, &is_map) && !is_map);
	CHECK(macrdna_fault_va_op_is_map(AMDGPU_VA_OP_CLEAR, &is_map) && !is_map);
	CHECK(!macrdna_fault_va_op_is_map(99u, &is_map));

	/* Wrong command */
	CHECK(!macrdna_fault_decode_gem_va(DRM_IOCTL_AMDGPU_CS, unaligned, len, &info));
	/* Truncated length */
	CHECK(!macrdna_fault_decode_gem_va(DRM_IOCTL_AMDGPU_GEM_VA, unaligned, len - 1, &info));
	CHECK(!macrdna_fault_decode_gem_va(DRM_IOCTL_AMDGPU_GEM_VA, unaligned, 32, &info));
	/* NULL args */
	CHECK(!macrdna_fault_decode_gem_va(DRM_IOCTL_AMDGPU_GEM_VA, NULL, len, &info));
	CHECK(!macrdna_fault_decode_gem_va(DRM_IOCTL_AMDGPU_GEM_VA, unaligned, len, NULL));

	/* Segment marked OUT only -> rejected */
	size_t out_len = build_gem_va_frame(
		raw, sizeof(raw), DRM_IOCTL_AMDGPU_GEM_VA, AMDGPU_VA_OP_UNMAP, 0x1000ULL, 0x1000ULL,
		sizeof(struct mlg_lx_frame) + sizeof(struct mlg_lx_segment), MLG_LX_SEG_OUT);
	CHECK(!macrdna_fault_decode_gem_va(DRM_IOCTL_AMDGPU_GEM_VA, raw, out_len, &info));

	/* Corrupt magic */
	size_t bad_len = build_gem_va_frame(
		raw, sizeof(raw), DRM_IOCTL_AMDGPU_GEM_VA, AMDGPU_VA_OP_CLEAR, 0x1000ULL, 0x1000ULL,
		sizeof(struct mlg_lx_frame) + sizeof(struct mlg_lx_segment), MLG_LX_SEG_IN);
	raw[0] ^= 0xFFu;
	CHECK(!macrdna_fault_decode_gem_va(DRM_IOCTL_AMDGPU_GEM_VA, raw, bad_len, &info));

	printf("[PASS] mlgx_gem_va_decoder\n");
}

static void test_mlgx_cs_decoder(void)
{
	uint8_t raw[1024];
	uint8_t *frame = raw + 1; /* intentionally unaligned */
	memset(raw, 0, sizeof(raw));

	const uint64_t arg_va = 0x500000001000ULL;
	const uint64_t chunks_arr_va = 0x500000002000ULL;
	const uint64_t chunk_va = 0x500000003000ULL;
	const uint64_t ib_va = 0x500000004000ULL;

	union drm_amdgpu_cs cs;
	memset(&cs, 0, sizeof(cs));
	cs.in.ctx_id = 77u;
	cs.in.num_chunks = 1u;
	cs.in.chunks = chunks_arr_va;

	uint64_t chunk_ptr = chunk_va;
	struct drm_amdgpu_cs_chunk chunk = {
		.chunk_id = AMDGPU_CHUNK_ID_IB,
		.length_dw = sizeof(struct drm_amdgpu_cs_chunk_ib) / 4u,
		.chunk_data = ib_va,
	};
	struct drm_amdgpu_cs_chunk_ib ib;
	memset(&ib, 0, sizeof(ib));
	ib.ip_type = AMDGPU_HW_IP_DMA;

	uint32_t off = (uint32_t)(sizeof(struct mlg_lx_frame) + 4u * sizeof(struct mlg_lx_segment));
	struct mlg_lx_segment segs[4] = {
		{.va = arg_va, .size = sizeof(cs), .dir = MLG_LX_SEG_INOUT, .data_offset = off},
		{.va = chunks_arr_va,
	         .size = sizeof(chunk_ptr),
	         .dir = MLG_LX_SEG_IN,
	         .data_offset = off + 24u},
		{.va = chunk_va,
	         .size = sizeof(chunk),
	         .dir = MLG_LX_SEG_IN,
	         .data_offset = off + 32u},
		{.va = ib_va, .size = sizeof(ib), .dir = MLG_LX_SEG_IN, .data_offset = off + 48u},
	};
	uint32_t total = off + 48u + (uint32_t)sizeof(ib);
	struct mlg_lx_frame hdr = {
		.magic = MLG_LX_FRAME_MAGIC,
		.version = MLG_LX_VERSION,
		.header_bytes = sizeof(hdr),
		.total_bytes = total,
		.cmd = DRM_IOCTL_AMDGPU_CS,
		.arg = arg_va,
		.nsegs = 4u,
	};

	memcpy(frame, &hdr, sizeof(hdr));
	memcpy(frame + sizeof(hdr), segs, sizeof(segs));
	memcpy(frame + segs[0].data_offset, &cs, sizeof(cs));
	memcpy(frame + segs[1].data_offset, &chunk_ptr, sizeof(chunk_ptr));
	memcpy(frame + segs[2].data_offset, &chunk, sizeof(chunk));
	memcpy(frame + segs[3].data_offset, &ib, sizeof(ib));

	struct macrdna_fault_cs_info cs_info;
	CHECK(macrdna_fault_decode_cs(DRM_IOCTL_AMDGPU_CS, frame, total, &cs_info));
	CHECK(cs_info.ctx_id == 77u);
	CHECK(cs_info.ip_type == AMDGPU_HW_IP_DMA);
	CHECK(cs_info.has_reply_offset);
	CHECK(cs_info.reply_offset == sizeof(struct mlg_lx_reply));

	/* Build unaligned MLGR reply carrying drm_amdgpu_cs_out.handle */
	uint8_t rep_raw[128];
	uint8_t *rep = rep_raw + 3;
	struct mlg_lx_reply rh = {
		.magic = MLG_LX_REPLY_MAGIC,
		.version = MLG_LX_VERSION,
		.header_bytes = sizeof(rh),
		.total_bytes = sizeof(rh) + sizeof(cs),
		.out_segments = 1u,
		.result = 0,
	};
	struct drm_amdgpu_cs_out cs_out = {.handle = 0x123456789ULL};
	memset(rep, 0, rh.total_bytes);
	memcpy(rep, &rh, sizeof(rh));
	memcpy(rep + sizeof(rh), &cs_out, sizeof(cs_out));
	CHECK(macrdna_fault_decode_cs_reply_seq(&cs_info, rep, rh.total_bytes) == 0x123456789ULL);
	CHECK(macrdna_fault_decode_cs_reply_seq(&cs_info, rep, sizeof(rh)) == 0ULL);

	/* reply_len > rh.total_bytes with reply_offset past rh.total_bytes must be rejected */
	struct mlg_lx_reply short_rh = rh;
	short_rh.total_bytes = sizeof(rh);
	memcpy(rep, &short_rh, sizeof(short_rh));
	CHECK(macrdna_fault_decode_cs_reply_seq(&cs_info, rep, sizeof(rh) + sizeof(cs)) == 0ULL);
	short_rh.total_bytes = sizeof(rh) - 4u;
	memcpy(rep, &short_rh, sizeof(short_rh));
	CHECK(macrdna_fault_decode_cs_reply_seq(&cs_info, rep, sizeof(rh) + sizeof(cs)) == 0ULL);

	/* Malformed CS frame (truncated) */
	CHECK(!macrdna_fault_decode_cs(DRM_IOCTL_AMDGPU_CS, frame, total - 1, &cs_info));

	/* CS frame with bogus chunks pointer still recovers ctx_id cleanly */
	cs.in.num_chunks = 1u;
	cs.in.chunks = UINT64_MAX - 4ULL;
	memcpy(frame + segs[0].data_offset, &cs, sizeof(cs));
	CHECK(macrdna_fault_decode_cs(DRM_IOCTL_AMDGPU_CS, frame, total, &cs_info));
	CHECK(cs_info.ctx_id == 77u);
	CHECK(cs_info.ip_type == UINT32_MAX);

	printf("[PASS] mlgx_cs_decoder\n");
}

int main(void)
{
	test_verdict_classification();
	test_overflow_edges();
	test_ring_wraparound_and_cs_summary();
	test_mlgx_gem_va_decoder();
	test_mlgx_cs_decoder();
	printf("All macrdna_fault_journal tests passed.\n");
	return 0;
}
