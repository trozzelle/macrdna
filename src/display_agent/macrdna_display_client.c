/*
 * macrdna display client: macrdna_display_client.c
 */
#include "macrdna_display_client.h"

#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

struct macrdna_disp_client {
	struct macrdna_client *wire;
};

static int32_t disp_client_wrap(struct macrdna_client *wire, macrdna_disp_client_t **out)
{
	macrdna_disp_client_t *cli = (macrdna_disp_client_t *)calloc(1, sizeof(*cli));
	if (!cli) {
		macrdna_client_close(wire);
		return -MACRDNA_LX_ENOMEM;
	}
	cli->wire = wire;
	*out = cli;
	return 0;
}

int32_t macrdna_disp_client_open(const char *sock_path, macrdna_disp_client_t **out)
{
	if (!out)
		return -MACRDNA_LX_EINVAL;
	*out = NULL;
	struct macrdna_client_opts opts = {
		.sock_path = sock_path,
		.timeout_ms = 10000u,
	};
	struct macrdna_client *wire = NULL;
	int32_t rc = macrdna_client_open(&opts, &wire);
	if (rc != 0)
		return rc;
	return disp_client_wrap(wire, out);
}

int32_t macrdna_disp_client_open_fd(int fd, uint32_t timeout_ms, macrdna_disp_client_t **out)
{
	if (!out)
		return -MACRDNA_LX_EINVAL;
	*out = NULL;
	struct macrdna_client_opts opts = {
		.adopted_fd = fd,
		.flags = MACRDNA_CLIENT_ADOPT_FD,
		.timeout_ms = timeout_ms,
	};
	struct macrdna_client *wire = NULL;
	int32_t rc = macrdna_client_open(&opts, &wire);
	if (rc != 0)
		return rc;
	return disp_client_wrap(wire, out);
}

int32_t macrdna_disp_client_ctrl(macrdna_disp_client_t *cli,
                                 const struct macrdna_display_ctrl_req *req,
                                 struct macrdna_display_ctrl_resp *resp)
{
	if (!cli || !req || !resp)
		return -MACRDNA_LX_EINVAL;
	memset(resp, 0, sizeof(*resp));
	return macrdna_client_call(cli->wire, MACRDNA_OP_DISPLAY_CTRL, req, (uint32_t)sizeof(*req),
	                           resp, (uint32_t)sizeof(*resp));
}

int32_t macrdna_disp_client_surface_alloc(macrdna_disp_client_t *cli, uint32_t width,
                                          uint32_t height, struct macrdna_disp_surface *surf)
{
	if (!cli || !surf || width == 0u || height == 0u)
		return -MACRDNA_LX_EINVAL;
	memset(surf, 0, sizeof(*surf));

	struct macrdna_display_surface_alloc_req req = {
		.width = width,
		.height = height,
		.stride = 0u,
	};
	struct macrdna_display_surface_alloc_resp resp;
	memset(&resp, 0, sizeof(resp));
	struct macrdna_mmap_extent *exts =
		(struct macrdna_mmap_extent *)calloc(MACRDNA_MAX_MMAP_EXTENTS, sizeof(*exts));
	if (!exts)
		return -MACRDNA_LX_ENOMEM;

	struct macrdna_rpc_req rpc = {
		.op = MACRDNA_OP_DISPLAY_SURFACE_ALLOC,
		.part0 = &req,
		.part0_len = (uint32_t)sizeof(req),
	};
	struct macrdna_rpc_reply rep = {
		.part0 = (uint8_t *)&resp,
		.part0_cap = (uint32_t)sizeof(resp),
		.part1 = (uint8_t *)exts,
		.part1_cap = MACRDNA_MAX_MMAP_EXTENTS * (uint32_t)sizeof(*exts),
	};
	int32_t rc = macrdna_client_call_ex(cli->wire, &rpc, &rep);
	if (rc != 0)
		goto out;
	if (rep.status != 0) {
		rc = rep.status;
		goto out;
	}
	if (rep.payload_len < sizeof(resp) || resp.nextents == 0u ||
	    resp.nextents > MACRDNA_MAX_MMAP_EXTENTS ||
	    rep.payload_len < sizeof(resp) + (size_t)resp.nextents * sizeof(exts[0])) {
		rc = -MACRDNA_LX_EPROTO;
		goto fail_remote;
	}
	if (resp.surface_id == 0u || resp.size == 0u ||
	    (uint64_t)resp.stride < (uint64_t)width * 4ULL ||
	    (uint64_t)resp.stride * height > resp.size) {
		rc = -MACRDNA_LX_EPROTO;
		goto fail_remote;
	}

	struct macrdna_map_req mreq = {
		.length = resp.size,
		.prot = PROT_READ | PROT_WRITE,
		.flags = MACRDNA_MAP_ROLLBACK_UNMAP,
		.extents = exts,
		.nextents = resp.nextents,
	};
	void *va = NULL;
	rc = macrdna_client_map(cli->wire, &mreq, &va);
	if (rc != 0)
		goto fail_remote;

	surf->surface_id = resp.surface_id;
	surf->width = width;
	surf->height = height;
	surf->stride = resp.stride;
	surf->size = resp.size;
	surf->cpu_ptr = va;
	rc = 0;
	goto out;

fail_remote:
	if (resp.surface_id != 0u) {
		struct macrdna_display_surface_free_req freq = {.surface_id = resp.surface_id};
		(void)macrdna_client_call(cli->wire, MACRDNA_OP_DISPLAY_SURFACE_FREE, &freq,
		                          (uint32_t)sizeof(freq), NULL, 0);
	}
out:
	free(exts);
	return rc;
}

int32_t macrdna_disp_client_surface_free(macrdna_disp_client_t *cli,
                                         struct macrdna_disp_surface *surf)
{
	if (!cli || !surf)
		return -MACRDNA_LX_EINVAL;
	if (surf->surface_id == 0u)
		return 0;

	int32_t rc = 0;
	if (surf->cpu_ptr && surf->size > 0u && munmap(surf->cpu_ptr, (size_t)surf->size) != 0)
		rc = -MACRDNA_LX_EINVAL;

	struct macrdna_display_surface_free_req freq = {.surface_id = surf->surface_id};
	int32_t frc = macrdna_client_call(cli->wire, MACRDNA_OP_DISPLAY_SURFACE_FREE, &freq,
	                                  (uint32_t)sizeof(freq), NULL, 0);
	memset(surf, 0, sizeof(*surf));
	return rc != 0 ? rc : frc;
}

int32_t macrdna_disp_client_present(macrdna_disp_client_t *cli, uint32_t surface_id,
                                    const struct macrdna_display_rect_wire *rects,
                                    uint32_t rect_count,
                                    const struct macrdna_display_move_wire *moves,
                                    uint32_t move_count, uint64_t capture_ns,
                                    struct macrdna_display_stats_wire *stats_out)
{
	if (!cli || surface_id == 0u || rect_count > MACRDNA_DISPLAY_MAX_RECTS ||
	    move_count > MACRDNA_DISPLAY_MAX_MOVES || (rect_count > 0u && !rects) ||
	    (move_count > 0u && !moves))
		return -MACRDNA_LX_EINVAL;

	/* Wire layout: header, rect[rect_count], move[move_count]. */
	uint8_t msg[sizeof(struct macrdna_display_present_req) +
	            MACRDNA_DISPLAY_MAX_RECTS * sizeof(struct macrdna_display_rect_wire) +
	            MACRDNA_DISPLAY_MAX_MOVES * sizeof(struct macrdna_display_move_wire)];
	struct macrdna_display_present_req hdr;
	memset(&hdr, 0, sizeof(hdr));
	hdr.surface_id = surface_id;
	hdr.rect_count = rect_count;
	hdr.move_count = move_count;
	hdr.capture_ns = capture_ns;
	memcpy(msg, &hdr, sizeof(hdr));

	uint8_t *p = msg + sizeof(hdr);
	if (rect_count > 0u) {
		memcpy(p, rects, (size_t)rect_count * sizeof(rects[0]));
		p += (size_t)rect_count * sizeof(rects[0]);
	}
	if (move_count > 0u) {
		memcpy(p, moves, (size_t)move_count * sizeof(moves[0]));
		p += (size_t)move_count * sizeof(moves[0]);
	}

	struct macrdna_display_stats_wire stats;
	memset(&stats, 0, sizeof(stats));
	int32_t rc = macrdna_client_call(cli->wire, MACRDNA_OP_DISPLAY_PRESENT, msg,
	                                 (uint32_t)(p - msg), &stats, (uint32_t)sizeof(stats));
	if (rc == 0 && stats_out)
		*stats_out = stats;
	return rc;
}

bool macrdna_disp_client_is_gone(const macrdna_disp_client_t *cli)
{
	return !cli || macrdna_client_is_gone(cli->wire);
}

void macrdna_disp_client_close(macrdna_disp_client_t *cli)
{
	if (!cli)
		return;
	macrdna_client_close(cli->wire);
	free(cli);
}
