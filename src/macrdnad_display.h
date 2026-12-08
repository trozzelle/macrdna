/*
 * macrdna: macrdnad_display.h
 *
 * Daemon-side display control and LX_SCANOUT dispatcher.
 * Pure C11 interface with injected hardware ops so all protocol validation,
 * auto-connector/preferred-mode resolution, async scanout dispatch, and
 * per-client disconnect draining are tested offline under ASan/UBSan.
 */
#ifndef MACRDNA_MACRDNAD_DISPLAY_H
#define MACRDNA_MACRDNAD_DISPLAY_H

#include "macrdna_wire.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct macrdnad_display;

struct macrdnad_display_ops {
	int  (*status)(void *hw_ctx, struct macrdna_display_report_wire *out);
	int  (*probe)(void *hw_ctx, struct macrdna_display_report_wire *out);
	int  (*modes)(void *hw_ctx, const char *connector, struct macrdna_display_modes_wire *out);
	int  (*monitor)(void *hw_ctx, const char *connector, struct macrdna_display_monitor_wire *out);
	int  (*output_on)(void *hw_ctx, const char *connector, uint32_t width, uint32_t height,
			  uint32_t refresh_mhz, struct macrdna_display_report_wire *out);
	int  (*output_off)(void *hw_ctx, struct macrdna_display_report_wire *out);
	int  (*show_pattern)(void *hw_ctx, const char *connector, uint32_t pattern,
			     struct macrdna_display_report_wire *out);
	int  (*stats)(void *hw_ctx, struct macrdna_display_stats_wire *out);
	void (*stop)(void *hw_ctx);
	int  (*surface_alloc)(void *hw_ctx, uint32_t width, uint32_t height, uint32_t stride,
			      uint64_t aligned_size, void **cpu_out, void **hw_surface_out);
	void (*surface_release)(void *hw_ctx, void *hw_surface);
	int  (*surface_present)(void *hw_ctx, void *hw_surface,
				const struct macrdna_display_rect_wire *rects, uint32_t rect_count,
				const struct macrdna_display_move_wire *moves, uint32_t move_count,
				uint64_t capture_ns,
				struct macrdna_display_stats_wire *stats_out);
	void (*attach_client)(void *hw_ctx, void *lx_client);
	int  (*scanout)(void *hw_ctx, void *lx_client,
			const struct macrdna_lx_scanout_req *req,
			struct macrdna_lx_scanout_state *state);
};

/* Production mac_linuxgpu/linuxu hardware ops (implemented in macrdnad_display_hw.c). */
const struct macrdnad_display_ops *macrdnad_display_rt_ops(void);

struct macrdnad_display *macrdnad_display_create(const struct macrdnad_display_ops *ops,
						 void *hw_ctx,
						 bool enabled);
#define MACRDNA_DISPLAY_DEFAULT_SURFACE_BUDGET_BYTES (256ULL << 20)

void macrdnad_display_set_surface_budget(struct macrdnad_display *disp, uint64_t budget_bytes);


/*
 * Wait for the scanout job in progress, discard jobs still queued, stop active display
 * outputs, and free. Safe with NULL.
 */
void macrdnad_display_destroy(struct macrdnad_display *disp);

bool macrdnad_display_is_enabled(const struct macrdnad_display *disp);

/* Wire display hooks onto a newly created rt_lx_client (no-op when disabled). */
void macrdnad_display_attach_client(struct macrdnad_display *disp, void *lx_client);
/* Release all display surfaces owned by owner_tag (call on peer disconnect). */
void macrdnad_display_cleanup_owner(struct macrdnad_display *disp, const void *owner_tag);


/*
 * Cancel the queued scanout jobs of lx_client without running them (their replies are
 * dropped) and block until the job the worker is running for it, if any, finishes.
 * Call on disconnect, before rt_lx_client_destroy.
 */
void macrdnad_display_drain_client(struct macrdnad_display *disp, void *lx_client);

/* Handle MACRDNA_OP_DISPLAY_CTRL synchronously (control-plane ops). */
void macrdnad_display_handle_ctrl(struct macrdnad_display *disp,
				  struct macrdna_peer *peer,
				  uint32_t req_id,
				  const void *payload,
				  uint32_t payload_len);

/*
 * Handle MACRDNA_OP_LX_SCANOUT asynchronously on a worker thread (non-blocking for recv loop).
 * A client may have at most 16 jobs queued or running; further requests fail with
 * -MACRDNA_LX_EAGAIN until earlier ones complete.
 */
void macrdnad_display_handle_scanout(struct macrdnad_display *disp,
				     struct macrdna_peer *peer,
				     void *lx_client,
				     uint32_t req_id,
				     const void *payload,
				     uint32_t payload_len);

/* Handle MACRDNA_OP_DISPLAY_SURFACE_ALLOC (0x22) */
void macrdnad_display_handle_surface_alloc(struct macrdnad_display *disp,
					   const struct macrdna_slab_ops *slab_ops,
					   struct macrdna_peer *peer,
					   const void *owner_tag,
					   uint32_t req_id,
					   const void *payload,
					   uint32_t payload_len);

/* Handle MACRDNA_OP_DISPLAY_SURFACE_FREE (0x23) */
void macrdnad_display_handle_surface_free(struct macrdnad_display *disp,
					  struct macrdna_peer *peer,
					  const void *owner_tag,
					  uint32_t req_id,
					  const void *payload,
					  uint32_t payload_len);

/* Handle MACRDNA_OP_DISPLAY_PRESENT (0x24) */
void macrdnad_display_handle_present(struct macrdnad_display *disp,
				     struct macrdna_peer *peer,
				     const void *owner_tag,
				     uint32_t req_id,
				     const void *payload,
				     uint32_t payload_len);

#ifdef __cplusplus
}
#endif

#endif /* MACRDNA_MACRDNAD_DISPLAY_H */
