/*
 * macrdna: macrdnad_display_hw.c
 *
 * Production mac_linuxgpu/linuxu hardware adapter for macrdnad_display.
 * Bridges macrdnad_display_ops to upstream rt_display_*() and rt_lx_scanout()
 * compiled into libmacamgdu-macrdna.a without modifying third_party/mac_linuxgpu.
 */
#include "macrdnad_display.h"

#include <rt/display.h>
#include <rt/lx_abi.h>
#include <rt/lx_files.h>
#include "tinygpu_bridge.h"
#include <rt/surface.h>
#include <stdlib.h>

#include <string.h>

_Static_assert(sizeof(struct macrdna_lx_scanout_req) == sizeof(struct mlg_lx_scanout),
	       "macrdna_lx_scanout_req must match mlg_lx_scanout");
_Static_assert(sizeof(struct macrdna_lx_scanout_state) == sizeof(struct mlg_lx_scanout_state),
	       "macrdna_lx_scanout_state must match mlg_lx_scanout_state");

static void copy_report_to_wire(const struct rt_display_report *src,
				struct macrdna_display_report_wire *dst)
{
	memset(dst, 0, sizeof(*dst));
	dst->version        = src->version;
	dst->connectors     = src->connectors;
	dst->showing        = src->showing;
	dst->pattern        = src->pattern;
	dst->fb_width       = src->fb_width;
	dst->fb_height      = src->fb_height;
	dst->fb_pitch       = src->fb_pitch;
	dst->crtcs          = src->crtcs;
	dst->fb_gpu_addr    = src->fb_gpu_addr;
	dst->fill_ns        = src->fill_ns;
	dst->commit_ns      = src->commit_ns;
	dst->probe_status   = src->probe_status;
	dst->commit_status  = src->commit_status;
	dst->restore_status = src->restore_status;
	dst->hotplug_epoch  = src->hotplug_epoch;

	uint32_t n = src->connectors;
	if (n > RT_DISPLAY_CONNECTORS_MAX)
		n = RT_DISPLAY_CONNECTORS_MAX;
	if (n > MACRDNA_DISPLAY_CONNECTORS_MAX)
		n = MACRDNA_DISPLAY_CONNECTORS_MAX;
	dst->connectors = n;

	for (uint32_t i = 0; i < n; i++) {
		const struct rt_display_connector *sc = &src->connector[i];
		struct macrdna_display_connector_wire *dc = &dst->connector[i];
		memcpy(dc->name, sc->name, sizeof(dc->name));
		dc->name[MACRDNA_SCANOUT_NAME_BYTES - 1u] = '\0';
		dc->id                = sc->id;
		dc->status            = sc->status;
		dc->modes             = sc->modes;
		dc->edid_bytes        = sc->edid_bytes;
		dc->preferred_width   = sc->preferred_width;
		dc->preferred_height  = sc->preferred_height;
		dc->preferred_refresh = sc->preferred_refresh;
		dc->lit               = sc->lit;
		dc->lit_width         = sc->lit_width;
		dc->lit_height        = sc->lit_height;
		dc->lit_refresh       = sc->lit_refresh;
		dc->crtc              = sc->crtc;
	}
}

static int rt_ops_status(void *hw_ctx, struct macrdna_display_report_wire *out)
{
	struct pci_dev *pdev = (struct pci_dev *)hw_ctx;
	struct rt_display_report rep;
	memset(&rep, 0, sizeof(rep));
	int r = rt_display_status(pdev, &rep);
	if (r == 0)
		copy_report_to_wire(&rep, out);
	return r;
}

static int rt_ops_probe(void *hw_ctx, struct macrdna_display_report_wire *out)
{
	struct pci_dev *pdev = (struct pci_dev *)hw_ctx;
	struct rt_display_report rep;
	memset(&rep, 0, sizeof(rep));
	int r = rt_display_probe(pdev, &rep);
	if (r == 0)
		copy_report_to_wire(&rep, out);
	return r;
}

static int rt_ops_modes(void *hw_ctx, const char *connector,
			struct macrdna_display_modes_wire *out)
{
	struct pci_dev *pdev = (struct pci_dev *)hw_ctx;
	struct rt_display_modes m;
	memset(&m, 0, sizeof(m));
	int r = rt_display_modes(pdev, connector, &m);
	if (r != 0)
		return r;

	memset(out, 0, sizeof(*out));
	out->version   = m.version;
	out->status    = m.status;
	out->total     = m.total;
	out->width_mm  = m.width_mm;
	out->height_mm = m.height_mm;

	uint32_t n = m.count;
	if (n > RT_DISPLAY_MODES_MAX)
		n = RT_DISPLAY_MODES_MAX;
	if (n > MACRDNA_DISPLAY_MODES_MAX)
		n = MACRDNA_DISPLAY_MODES_MAX;
	out->count = n;

	for (uint32_t i = 0; i < n; i++) {
		out->mode[i].width       = m.mode[i].width;
		out->mode[i].height      = m.mode[i].height;
		out->mode[i].refresh_mhz = m.mode[i].refresh_mhz;
		out->mode[i].clock_khz   = m.mode[i].clock_khz;
		out->mode[i].flags       = m.mode[i].flags;
	}
	return 0;
}

static int rt_ops_monitor(void *hw_ctx, const char *connector,
			  struct macrdna_display_monitor_wire *out)
{
	struct pci_dev *pdev = (struct pci_dev *)hw_ctx;
	struct rt_display_monitor mon;
	memset(&mon, 0, sizeof(mon));
	int r = rt_display_monitor(pdev, connector, &mon);
	if (r != 0)
		return r;

	memset(out, 0, sizeof(*out));
	out->status    = mon.status;
	out->width_mm  = mon.width_mm;
	out->height_mm = mon.height_mm;
	memcpy(out->name, mon.name, sizeof(out->name));
	out->name[MACRDNA_DISPLAY_MONITOR_NAME_BYTES - 1u] = '\0';
	return 0;
}

static int rt_ops_output_on(void *hw_ctx, const char *connector, uint32_t width,
			    uint32_t height, uint32_t refresh_mhz,
			    struct macrdna_display_report_wire *out)
{
	struct pci_dev *pdev = (struct pci_dev *)hw_ctx;
	struct rt_display_report rep;
	memset(&rep, 0, sizeof(rep));
	int r = rt_display_output(pdev, connector, width, height, refresh_mhz, &rep);
	if (r == 0)
		copy_report_to_wire(&rep, out);
	return r;
}

static int rt_ops_output_off(void *hw_ctx, struct macrdna_display_report_wire *out)
{
	struct pci_dev *pdev = (struct pci_dev *)hw_ctx;
	struct rt_display_report rep;
	memset(&rep, 0, sizeof(rep));
	int r = rt_display_off(pdev, &rep);
	if (r == 0)
		copy_report_to_wire(&rep, out);
	return r;
}

static int rt_ops_show_pattern(void *hw_ctx, const char *connector, uint32_t pattern,
			       struct macrdna_display_report_wire *out)
{
	struct pci_dev *pdev = (struct pci_dev *)hw_ctx;
	struct rt_display_report rep;
	memset(&rep, 0, sizeof(rep));
	int r = rt_display_show(pdev, connector, pattern, &rep);
	if (r == 0)
		copy_report_to_wire(&rep, out);
	return r;
}

static int rt_ops_stats(void *hw_ctx, struct macrdna_display_stats_wire *out)
{
	struct pci_dev *pdev = (struct pci_dev *)hw_ctx;
	struct rt_display_present_stats st;
	memset(&st, 0, sizeof(st));
	int r = rt_display_stats(pdev, &st);
	if (r != 0)
		return r;

	memset(out, 0, sizeof(*out));
	out->version         = st.version;
	out->engines         = st.engines;
	out->frames_received = st.frames_received;
	out->frames_flipped  = st.frames_flipped;
	out->frames_replaced = st.frames_replaced;
	out->copy_jobs       = st.copy_jobs;
	out->bytes           = st.bytes;
	out->copy_submit_ns  = st.copy_submit_ns;
	out->copy_gpu_ns     = st.copy_gpu_ns;
	out->latency_ns      = st.latency_ns;
	out->latency_max_ns  = st.latency_max_ns;
	out->last_bytes      = st.last_bytes;
	out->last_copy_gpu_ns = st.last_copy_gpu_ns;
	out->last_latency_ns = st.last_latency_ns;
	out->error           = st.error;
	out->full_frames     = st.full_frames;
	out->aperture_ops    = st.aperture_ops;
	out->vram_bytes      = st.vram_bytes;
	out->moved_rows      = st.moved_rows;
	out->moves_dropped   = st.moves_dropped;
	return 0;
}

struct slab_surface_provider_ctx {
	void *cpu_addr;
	void (*backing_released)(void *release_ctx);
	void *release_ctx;
};

/* Runs once the driver has destroyed the surface's buffer, possibly on a TTM worker. */
static void slab_surface_provider_release(void *ctx)
{
	struct slab_surface_provider_ctx *p = (struct slab_surface_provider_ctx *)ctx;
	if (!p)
		return;
	if (p->cpu_addr)
		(void)macrdna_bridge_free_slab(p->cpu_addr);
	/* The slab is back in the pool: only now do its bytes count as free again. */
	if (p->backing_released)
		p->backing_released(p->release_ctx);
	free(p);
}

static int rt_ops_surface_alloc(void *hw_ctx, uint32_t width, uint32_t height, uint32_t stride,
				uint64_t aligned_size,
				void (*backing_released)(void *release_ctx), void *release_ctx,
				void **cpu_out, void **hw_surface_out)
{
	struct pci_dev *pdev = (struct pci_dev *)hw_ctx;
	void *cpu_addr = NULL;
	uint64_t iova = 0;
	int r = macrdna_bridge_alloc_slab((size_t)aligned_size, &cpu_addr, &iova);
	/* The slab pool reports failure as -1, not as a Linux errno. */
	if (r != 0 || !cpu_addr)
		return -MACRDNA_LX_ENOMEM;

	struct slab_surface_provider_ctx *pctx =
		(struct slab_surface_provider_ctx *)calloc(1, sizeof(*pctx));
	if (!pctx) {
		(void)macrdna_bridge_free_slab(cpu_addr);
		return -MACRDNA_LX_ENOMEM;
	}
	pctx->cpu_addr         = cpu_addr;
	pctx->backing_released = backing_released;
	pctx->release_ctx      = release_ctx;

	struct rt_surface_segment seg = {
		.dma_address = iova,
		.length      = aligned_size,
	};
	struct rt_surface_provider prov = {
		.release = slab_surface_provider_release,
		.context = pctx,
	};
	struct rt_surface *surf = NULL;
	r = rt_surface_import(pdev, &seg, 1u, aligned_size, width, height, stride, &prov, &surf);
	if (r != 0 || !surf) {
		(void)macrdna_bridge_free_slab(cpu_addr);
		free(pctx);
		return r != 0 ? r : -MACRDNA_LX_EIO;
	}

	*cpu_out        = cpu_addr;
	*hw_surface_out = surf;
	return 0;
}

static void rt_ops_surface_release(void *hw_ctx, void *hw_surface)
{
	(void)hw_ctx;
	if (hw_surface)
		rt_surface_release((struct rt_surface *)hw_surface);
}

static int rt_ops_surface_present(void *hw_ctx, void *hw_surface,
				  const struct macrdna_display_rect_wire *rects, uint32_t rect_count,
				  const struct macrdna_display_move_wire *moves, uint32_t move_count,
				  uint64_t capture_ns,
				  struct macrdna_display_stats_wire *stats_out)
{
	struct pci_dev *pdev = (struct pci_dev *)hw_ctx;
	struct rt_surface *surf = (struct rt_surface *)hw_surface;
	if (!pdev || !surf)
		return -MACRDNA_LX_EINVAL;

	struct rt_surface_rect rt_rects[MACRDNA_DISPLAY_MAX_RECTS];
	struct rt_display_move rt_moves[MACRDNA_DISPLAY_MAX_MOVES];
	for (uint32_t i = 0; i < rect_count; i++) {
		rt_rects[i].x      = rects[i].x;
		rt_rects[i].y      = rects[i].y;
		rt_rects[i].width  = rects[i].width;
		rt_rects[i].height = rects[i].height;
	}
	for (uint32_t i = 0; i < move_count; i++) {
		rt_moves[i].x        = moves[i].x;
		rt_moves[i].y        = moves[i].y;
		rt_moves[i].width    = moves[i].width;
		rt_moves[i].height   = moves[i].height;
		rt_moves[i].src_y    = moves[i].src_y;
		rt_moves[i].reserved = 0u;
	}

	struct rt_display_present_stats st;
	memset(&st, 0, sizeof(st));
	/* rt_display_present takes over one hold on surf (released even on failure). */
	rt_surface_hold(surf);
	int r = rt_display_present(pdev, surf,
				   rect_count ? rt_rects : NULL, rect_count,
				   move_count ? rt_moves : NULL, move_count,
				   capture_ns, &st);
	if (r == 0 && stats_out) {
		memset(stats_out, 0, sizeof(*stats_out));
		stats_out->version          = st.version;
		stats_out->engines          = st.engines;
		stats_out->frames_received  = st.frames_received;
		stats_out->frames_flipped   = st.frames_flipped;
		stats_out->frames_replaced  = st.frames_replaced;
		stats_out->copy_jobs        = st.copy_jobs;
		stats_out->bytes            = st.bytes;
		stats_out->copy_submit_ns   = st.copy_submit_ns;
		stats_out->copy_gpu_ns      = st.copy_gpu_ns;
		stats_out->latency_ns       = st.latency_ns;
		stats_out->latency_max_ns   = st.latency_max_ns;
		stats_out->last_bytes       = st.last_bytes;
		stats_out->last_copy_gpu_ns = st.last_copy_gpu_ns;
		stats_out->last_latency_ns  = st.last_latency_ns;
		stats_out->error            = st.error;
		stats_out->full_frames      = st.full_frames;
		stats_out->aperture_ops     = st.aperture_ops;
		stats_out->vram_bytes       = st.vram_bytes;
		stats_out->moved_rows       = st.moved_rows;
		stats_out->moves_dropped    = st.moves_dropped;
	}
	return r;
}

static void rt_ops_stop(void *hw_ctx)
{
	(void)hw_ctx;
	rt_display_stop();
}

static void rt_ops_attach_client(void *hw_ctx, void *lx_client)
{
	(void)hw_ctx;
	rt_lx_client_set_display((struct rt_lx_client *)lx_client, &rt_display_lx_hooks);
}

static int rt_ops_scanout(void *hw_ctx, void *lx_client,
			  const struct macrdna_lx_scanout_req *req,
			  struct macrdna_lx_scanout_state *state)
{
	(void)hw_ctx;
	struct mlg_lx_scanout mreq;
	struct mlg_lx_scanout_state mstate;
	memcpy(&mreq, req, sizeof(mreq));
	memset(&mstate, 0, sizeof(mstate));
	int r = rt_lx_scanout((struct rt_lx_client *)lx_client, &mreq, &mstate);
	memcpy(state, &mstate, sizeof(*state));
	return r;
}

static const struct macrdnad_display_ops g_rt_display_ops = {
	.status        = rt_ops_status,
	.probe         = rt_ops_probe,
	.modes         = rt_ops_modes,
	.monitor       = rt_ops_monitor,
	.output_on     = rt_ops_output_on,
	.output_off    = rt_ops_output_off,
	.show_pattern  = rt_ops_show_pattern,
	.stats         = rt_ops_stats,
	.stop          = rt_ops_stop,
	.surface_alloc   = rt_ops_surface_alloc,
	.surface_release = rt_ops_surface_release,
	.surface_present = rt_ops_surface_present,
	.attach_client = rt_ops_attach_client,
	.scanout       = rt_ops_scanout,
};

const struct macrdnad_display_ops *macrdnad_display_rt_ops(void)
{
	return &g_rt_display_ops;
}
