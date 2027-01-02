/*
 * macrdna display agent: macrdna_display_blit.h
 *
 * Metal dirty-rect blit from a captured IOSurface into a DART slab-backed
 * staging surface. The slab mapping is wrapped zero-copy as an MTLBuffer and
 * exposed as a linear BGRA8Unorm texture, so the blit lands directly in the
 * pages the daemon scans out from.
 *
 * The module also owns the pure bookkeeping around that blit: dirty-rect
 * clipping and coalescing, the damage each staging surface still owes, and
 * the tracking that keeps a surface from being rewritten while the daemon's
 * copy engine can still read it. None of that needs Metal.
 */
#ifndef MACRDNA_DISPLAY_BLIT_H
#define MACRDNA_DISPLAY_BLIT_H

#include "macrdna_metal.h"
#include "macrdna_wire.h"

#include <IOSurface/IOSurfaceRef.h>

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct macrdna_display_blit_target macrdna_display_blit_target_t;

/*
 * Wrap a 16 KiB-aligned slab mapping (stride * height <= size) with
 * MACRDNA_METAL_FLAG_ZERO_COPY_ONLY and create its linear BGRA8Unorm texture.
 * backing_free runs from macrdna_display_blit_target_destroy() after the
 * MTLTexture and MTLBuffer are released; it is never invoked when create fails.
 * Returns 0 or a negative errno.
 */
int macrdna_display_blit_target_create(macrdna_metal_ctx_t *ctx, void *cpu_ptr, size_t size,
                                       uint32_t width, uint32_t height, uint32_t stride,
                                       macrdna_metal_backing_free_fn backing_free,
                                       void *backing_ctx, macrdna_display_blit_target_t **out);

/* Release texture, then buffer, then run backing_free. Safe with NULL. */
int macrdna_display_blit_target_destroy(macrdna_display_blit_target_t *target);

/*
 * Copy each dirty rect (clipped to both surfaces) from src to the target in
 * one blit command buffer, wait for completion, then publish to the GPU.
 * rect_count == 0 copies the whole overlapping area.
 * Returns 0 or a negative errno.
 */
int macrdna_display_blit_dirty_rects(macrdna_metal_ctx_t *ctx,
                                     macrdna_display_blit_target_t *target, IOSurfaceRef src,
                                     const struct macrdna_display_rect_wire *rects,
                                     uint32_t rect_count);

/* ------------------------------------------------------------------------- */
/* Dirty-rect geometry                                                        */
/* ------------------------------------------------------------------------- */

/* Half-open pixel box [x0, x1) x [y0, y1). A valid box is never empty. */
struct macrdna_display_box {
	uint32_t x0, y0, x1, y1;
};

/* Clip a wire rect to a width x height surface; false when nothing is left. */
bool macrdna_display_box_clip(const struct macrdna_display_rect_wire *rect, uint32_t width,
                              uint32_t height, struct macrdna_display_box *out);

/*
 * Clip a floating-point rect (a ScreenCaptureKit dirty rect) to a
 * width x height surface, growing it outward to whole pixels; false when
 * nothing is left. NaN and infinite coordinates are clamped like any other
 * out-of-range value and never produce a box outside the surface.
 */
bool macrdna_display_box_clip_f(double x, double y, double w, double h, uint32_t width,
                                uint32_t height, struct macrdna_display_box *out);

struct macrdna_display_box macrdna_display_box_union(struct macrdna_display_box a,
                                                     struct macrdna_display_box b);

struct macrdna_display_rect_wire macrdna_display_box_rect(struct macrdna_display_box box);

/*
 * Collects one frame's clipped dirty boxes without allocating: the first
 * MACRDNA_DISPLAY_MAX_RECTS stay individual, bbox covers every box added.
 */
struct macrdna_display_damage {
	struct macrdna_display_box box[MACRDNA_DISPLAY_MAX_RECTS];
	struct macrdna_display_box bbox;
	uint32_t count; /* boxes added; may exceed MACRDNA_DISPLAY_MAX_RECTS */
};

void macrdna_display_damage_init(struct macrdna_display_damage *damage);
void macrdna_display_damage_add(struct macrdna_display_damage *damage,
                                struct macrdna_display_box box);

/*
 * Wire rects for a present: every box, or the bounding box alone when more
 * than MACRDNA_DISPLAY_MAX_RECTS were added. out holds
 * MACRDNA_DISPLAY_MAX_RECTS entries. Returns the rect count (0 when empty).
 */
uint32_t macrdna_display_damage_rects(const struct macrdna_display_damage *damage,
                                      struct macrdna_display_rect_wire *out);

/* ------------------------------------------------------------------------- */
/* Staging ring                                                               */
/* ------------------------------------------------------------------------- */

/*
 * A fixed set of staging surfaces the agent cycles through. The ring does two
 * jobs.
 *
 * Damage: a surface lags behind the newest frame by the damage of the frames
 * it did not receive. The ring keeps that union per surface, so one blit of
 * macrdna_display_ring_region() makes the surface a complete copy of the
 * newest frame. A surface that was never written, or whose last blit failed,
 * is stale and is blitted whole.
 *
 * In-flight tracking: macrdnad accepts a present into a one-frame mailbox and
 * its worker copies, then flips, frames in arrival order, reading a surface
 * until that frame has flipped. The present and MACRDNA_DISP_STATS counters
 * describe that queue:
 *   frames_received  presents accepted so far, the current one included;
 *   frames_replaced  frames dropped unread because a newer one arrived while
 *                    they still sat in the mailbox;
 *   frames_flipped   frames that reached the screen.
 * A frame is finished with once it was replaced, or once frames_flipped
 * reaches frames_received - frames_replaced as counted when it was presented.
 * macrdna_display_ring_acquire() only hands out surfaces whose frame is
 * finished with, so a blit never overwrites pixels the copy engine is
 * still reading.
 */
#define MACRDNA_DISPLAY_RING_MAX 8u

struct macrdna_display_ring_slot {
	bool stale;   /* content does not match the newest frame */
	bool has_acc; /* acc is the damage this surface still owes */
	struct macrdna_display_box acc;
	bool in_flight;     /* presented at least once: flip_rank is valid */
	bool replaced;      /* its frame was dropped from the mailbox unread */
	uint64_t flip_rank; /* frames_flipped needed before it is finished with */
};

struct macrdna_display_ring {
	uint32_t nslots;
	uint32_t next; /* rotation cursor */
	int32_t last;  /* slot of the newest present, -1 before the first */
	bool have_stats;
	uint64_t received, flipped, replaced; /* newest counters seen */
	struct macrdna_display_ring_slot slot[MACRDNA_DISPLAY_RING_MAX];
};

/* nslots is clamped to 1..MACRDNA_DISPLAY_RING_MAX. Every surface starts stale. */
void macrdna_display_ring_init(struct macrdna_display_ring *ring, uint32_t nslots);

/* Record the bounding damage of a captured frame against every up-to-date surface. */
void macrdna_display_ring_add_damage(struct macrdna_display_ring *ring,
                                     struct macrdna_display_box frame);

/*
 * Pick the next surface (in rotation order) the daemon is finished with.
 * False when every surface may still be read: wait for macrdna_display_ring_observe().
 */
bool macrdna_display_ring_acquire(struct macrdna_display_ring *ring, uint32_t *slot);

/*
 * What to blit into an acquired surface: true with the owed damage in *out, or
 * false when the whole surface must be written.
 */
bool macrdna_display_ring_region(const struct macrdna_display_ring *ring, uint32_t slot,
                                 struct macrdna_display_box *out);

/* The surface now holds the newest frame. */
void macrdna_display_ring_written(struct macrdna_display_ring *ring, uint32_t slot);

/* A blit failed: no surface can be trusted to hold the newest frame. */
void macrdna_display_ring_invalidate(struct macrdna_display_ring *ring);

/*
 * The daemon accepted a present of this surface and returned st. False when
 * the counters cannot describe this pipeline (they went backwards, or more
 * frames finished than were received), e.g. after the output was restarted
 * or reset: the session has to be rebuilt.
 */
bool macrdna_display_ring_presented(struct macrdna_display_ring *ring, uint32_t slot,
                                    const struct macrdna_display_stats_wire *st);

/* Fold in a MACRDNA_DISP_STATS snapshot taken without presenting. Same contract. */
bool macrdna_display_ring_observe(struct macrdna_display_ring *ring,
                                  const struct macrdna_display_stats_wire *st);

/* ------------------------------------------------------------------------- */
/* Mirrored mode                                                              */
/* ------------------------------------------------------------------------- */

/*
 * Refresh rate (mHz) the virtual display and the capture mirror: the lit
 * connector's own rate when it reports one (Hz, or mHz above 1000), else the
 * progressive mode of that size in modes (the preferred one first), else
 * 60 Hz. Clamped to 1..1000 Hz so it is always a valid frame interval.
 */
uint32_t macrdna_display_resolve_refresh_mhz(uint32_t lit_refresh,
                                             const struct macrdna_display_modes_wire *modes,
                                             uint32_t width, uint32_t height);

#ifdef __cplusplus
}
#endif

#endif /* MACRDNA_DISPLAY_BLIT_H */
