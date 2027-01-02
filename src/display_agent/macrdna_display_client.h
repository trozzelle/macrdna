/*
 * macrdna display client: macrdna_display_client.h
 *
 * Pure-C11 wrapper over the Wire v2 client seam for the display ops
 * (MACRDNA_OP_DISPLAY_CTRL / SURFACE_ALLOC / SURFACE_FREE / PRESENT).
 * Surfaces are DART slab-backed staging buffers mapped into this process
 * through the Slab Bundle returned by SURFACE_ALLOC.
 *
 * Every function returns 0 on success or a negative Linux wire errno
 * (-MACRDNA_LX_*), matching the macrdna_client_* contract.
 */
#ifndef MACRDNA_DISPLAY_CLIENT_H
#define MACRDNA_DISPLAY_CLIENT_H

#include "macrdna_wire.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct macrdna_disp_client macrdna_disp_client_t;

struct macrdna_disp_surface {
	uint32_t surface_id;
	uint32_t width;
	uint32_t height;
	uint32_t stride; /* bytes per row chosen by the daemon */
	uint64_t size;   /* page-aligned mapping length in bytes */
	void *cpu_ptr;   /* MAP_SHARED view of the slab-backed surface */
};

/* Connect to the daemon socket (NULL/empty: $MACRDNA_SOCKET or default). */
int32_t macrdna_disp_client_open(const char *sock_path, macrdna_disp_client_t **out);

/* Adopt an already connected stream socket (takes ownership of fd on success). */
int32_t macrdna_disp_client_open_fd(int fd, uint32_t timeout_ms, macrdna_disp_client_t **out);

/* MACRDNA_OP_DISPLAY_CTRL round trip. */
int32_t macrdna_disp_client_ctrl(macrdna_disp_client_t *cli,
                                 const struct macrdna_display_ctrl_req *req,
                                 struct macrdna_display_ctrl_resp *resp);

/* Allocate a width x height BGRA surface and map its slab extents. */
int32_t macrdna_disp_client_surface_alloc(macrdna_disp_client_t *cli, uint32_t width,
                                          uint32_t height, struct macrdna_disp_surface *surf);

/* Unmap the surface and release it in the daemon. Zeroes *surf. */
int32_t macrdna_disp_client_surface_free(macrdna_disp_client_t *cli,
                                         struct macrdna_disp_surface *surf);

/* Submit dirty rects and row moves for a surface already written by the host. */
int32_t macrdna_disp_client_present(macrdna_disp_client_t *cli, uint32_t surface_id,
                                    const struct macrdna_display_rect_wire *rects,
                                    uint32_t rect_count,
                                    const struct macrdna_display_move_wire *moves,
                                    uint32_t move_count, uint64_t capture_ns,
                                    struct macrdna_display_stats_wire *stats_out);

bool macrdna_disp_client_is_gone(const macrdna_disp_client_t *cli);

void macrdna_disp_client_close(macrdna_disp_client_t *cli);

#ifdef __cplusplus
}
#endif

#endif /* MACRDNA_DISPLAY_CLIENT_H */
