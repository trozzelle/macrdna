/*
 * macrdna display agent: macrdna_display_blit.h
 *
 * Metal dirty-rect blit from a captured IOSurface into a DART slab-backed
 * staging surface. The slab mapping is wrapped zero-copy as an MTLBuffer and
 * exposed as a linear BGRA8Unorm texture, so the blit lands directly in the
 * pages the daemon scans out from.
 */
#ifndef MACRDNA_DISPLAY_BLIT_H
#define MACRDNA_DISPLAY_BLIT_H

#include "macrdna_metal.h"
#include "macrdna_wire.h"

#include <IOSurface/IOSurfaceRef.h>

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
int macrdna_display_blit_target_create(macrdna_metal_ctx_t *ctx,
				       void *cpu_ptr, size_t size,
				       uint32_t width, uint32_t height, uint32_t stride,
				       macrdna_metal_backing_free_fn backing_free,
				       void *backing_ctx,
				       macrdna_display_blit_target_t **out);

/* Release texture, then buffer, then run backing_free. Safe with NULL. */
int macrdna_display_blit_target_destroy(macrdna_display_blit_target_t *target);

/*
 * Copy each dirty rect (clipped to both surfaces) from src to the target in
 * one blit command buffer, wait for completion, then publish to the GPU.
 * rect_count == 0 copies the whole overlapping area.
 * Returns 0 or a negative errno.
 */
int macrdna_display_blit_dirty_rects(macrdna_metal_ctx_t *ctx,
				     macrdna_display_blit_target_t *target,
				     IOSurfaceRef src,
				     const struct macrdna_display_rect_wire *rects,
				     uint32_t rect_count);

#ifdef __cplusplus
}
#endif

#endif /* MACRDNA_DISPLAY_BLIT_H */
