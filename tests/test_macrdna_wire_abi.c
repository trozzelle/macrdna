/*
 * Cross-architecture Wire v2 ABI layout dumper & verifier.
 * Compiled as both -arch arm64 and -arch x86_64 and diffed to prove
 * byte-for-byte identical struct sizes and field offsets between x86_64
 * Rosetta 2 clients and the native arm64 macrdnad daemon.
 */
#include "macrdna_wire.h"

#include <stddef.h>
#include <stdio.h>

#define DUMP_TYPE(T) printf("sizeof(%s)=%zu alignof=%zu\n", #T, sizeof(T), _Alignof(T))
#define DUMP_OFF(T, F) printf("  %s.%s=%zu\n", #T, #F, offsetof(T, F))

int main(void)
{
	DUMP_TYPE(struct macrdna_msg_hdr);
	DUMP_OFF(struct macrdna_msg_hdr, magic);
	DUMP_OFF(struct macrdna_msg_hdr, version);
	DUMP_OFF(struct macrdna_msg_hdr, op);
	DUMP_OFF(struct macrdna_msg_hdr, flags);
	DUMP_OFF(struct macrdna_msg_hdr, req_id);
	DUMP_OFF(struct macrdna_msg_hdr, payload_len);
	DUMP_OFF(struct macrdna_msg_hdr, status);

	DUMP_TYPE(struct macrdna_slab_bundle_hdr);
	DUMP_TYPE(struct macrdna_slab_desc);
	DUMP_TYPE(struct macrdna_mmap_extent);
	DUMP_OFF(struct macrdna_mmap_extent, backing);
	DUMP_OFF(struct macrdna_mmap_extent, slab_or_bar);
	DUMP_OFF(struct macrdna_mmap_extent, offset);
	DUMP_OFF(struct macrdna_mmap_extent, bytes);

	DUMP_TYPE(struct macrdna_lx_identity_resp);
	DUMP_TYPE(struct macrdna_lx_open_req);
	DUMP_TYPE(struct macrdna_lx_open_resp);
	DUMP_TYPE(struct macrdna_lx_close_req);
	DUMP_TYPE(struct macrdna_lx_ioctl_req);
	DUMP_TYPE(struct macrdna_lx_ioctl_resp);
	DUMP_TYPE(struct macrdna_lx_mmap_req);
	DUMP_TYPE(struct macrdna_lx_mmap_resp);
	DUMP_TYPE(struct macrdna_lx_mmap_commit_req);
	DUMP_TYPE(struct macrdna_lx_munmap_req);
	DUMP_TYPE(struct macrdna_lx_bar_rw_req);
	DUMP_TYPE(struct macrdna_lx_bar_rw_resp);
	DUMP_TYPE(struct macrdna_lx_kfd_topology_resp);

	DUMP_TYPE(struct macrdna_telemetry_resp);
	DUMP_OFF(struct macrdna_telemetry_resp, vram_total_bytes);
	DUMP_OFF(struct macrdna_telemetry_resp, dart_pool_bytes);
	DUMP_OFF(struct macrdna_telemetry_resp, gfx_target_version);
	DUMP_OFF(struct macrdna_telemetry_resp, reserved_tail);

	DUMP_TYPE(struct macrdna_power_state_resp);
	DUMP_TYPE(struct macrdna_power_set_req);

	return 0;
}
