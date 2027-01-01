/*
 * macrdna Stage 2b: macrdna_wsi_metal.h
 *
 * Pure-C11 public ABI for libmacrdna_wsi_metal.dylib — a zero-copy
 * CAMetalLayer presenter for swapchain images that live in 16 KiB-aligned
 * macrdna slabs. Each swapchain image is wrapped as a linear MTLTexture over
 * the slab (no CPU copy), and a dedicated worker thread waits on the
 * producer's fence, then blits (or, when size/format differ, draws) the image
 * into the layer's next drawable.
 *
 * Formats use VkFormat numeric values so a Vulkan WSI layer can forward them
 * unchanged; no Vulkan, Objective-C, or Metal header is needed to include
 * this file. The CAMetalLayer is passed as an opaque pointer.
 *
 * Error convention: 0 on success, negative POSIX errno on failure.
 */
#ifndef MACRDNA_WSI_METAL_H
#define MACRDNA_WSI_METAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "macrdna_wsi_shm.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MACRDNA_WSI_METAL_ABI_VERSION 1u

#define MACRDNA_WSI_METAL_MAX_IMAGES 16u

enum macrdna_wsi_present_mode {
	/* Every frame is shown in order; vsync-locked. */
	MACRDNA_WSI_PRESENT_FIFO = 0,
	/* Only the newest not-yet-started frame is kept; older ones are dropped. */
	MACRDNA_WSI_PRESENT_MAILBOX = 1,
	/* Every frame is shown in order; not vsync-locked. */
	MACRDNA_WSI_PRESENT_IMMEDIATE = 2,
};

/* Supported formats (values match VkFormat). */
enum macrdna_wsi_format {
	MACRDNA_WSI_FMT_R8G8B8A8_UNORM = 37,
	MACRDNA_WSI_FMT_R8G8B8A8_SRGB = 43,
	MACRDNA_WSI_FMT_B8G8R8A8_UNORM = 44,
	MACRDNA_WSI_FMT_B8G8R8A8_SRGB = 50,
	MACRDNA_WSI_FMT_A2B10G10R10_UNORM = 64,
	MACRDNA_WSI_FMT_R16G16B16A16_SFLOAT = 97,
};

/*
 * One swapchain image backed by a slab. cpu_ptr and map_size must be 16 KiB
 * aligned and map_size >= bytes_per_row * height. All images of one
 * presenter must share width, height and vk_format; width and height are at
 * most 16384 (the 2D texture edge every supported GPU is guaranteed to accept).
 */
struct macrdna_wsi_image_desc {
	void *cpu_ptr;
	size_t map_size;
	uint32_t width;
	uint32_t height;
	uint32_t bytes_per_row;
	uint32_t vk_format;
};

struct macrdna_wsi_stats {
	uint64_t frames_enqueued;  /* accepted by present() */
	uint64_t frames_presented; /* completed on the GPU and handed to the layer */
	uint64_t frames_dropped;   /* superseded in MAILBOX mode before pickup */
	uint64_t fence_timeouts;   /* wait_fn reported a non-zero result */
	uint64_t drawable_misses;  /* frame skipped: no drawable or submission failure */
	bool all_zero_copy;        /* every image is a linear texture over its slab */
};

/*
 * Blocks until the producer's work for fence_token has finished, or until
 * timeout_ns elapses. Returns 0 when signalled, non-zero on timeout/error.
 * Called from the presenter's worker thread.
 */
typedef int (*macrdna_wsi_wait_fence_fn)(void *ctx, uint64_t fence_token, uint64_t timeout_ns);

/*
 * Called exactly once for every frame accepted by present(), when the
 * presenter no longer reads the image (after GPU completion, or immediately
 * if the frame is dropped, skipped, or discarded at destroy or when a
 * replacement presenter retires this one). May be invoked from the worker
 * thread, a Metal completion thread, the thread calling present() (MAILBOX
 * drops), or the thread calling destroy() or creating the replacement.
 */
typedef void (*macrdna_wsi_release_image_fn)(void *ctx, uint32_t image_index);

struct macrdna_wsi_metal;

uint32_t macrdna_wsi_metal_abi_version(void);

/*
 * Report the layer's drawable extent in pixels (drawableSize, or bounds *
 * contentsScale when drawableSize is unset) and its contentsScale.
 * scale_out may be NULL.
 */
int macrdna_wsi_metal_query_layer_extent(const void *ca_metal_layer, uint32_t *width_out,
                                         uint32_t *height_out, float *scale_out);

/*
 * Create a presenter bound to ca_metal_layer (retained). present_mode is a
 * enum macrdna_wsi_present_mode value. wait_fn may be NULL (frames are
 * treated as already signalled); release_fn is required.
 *
 * A layer is driven by one presenter at a time. If a presenter created by
 * this library is still bound to ca_metal_layer, create() first retires it:
 * its unstarted frames are released, its worker stops, producers blocked in
 * present() return -ESHUTDOWN and in-flight GPU work completes. The retired
 * presenter then only supports get_stats() and destroy(). The layer is
 * reconfigured once creation can no longer fail, so a failed create leaves
 * both the layer and any bound presenter untouched. Callers serialize
 * create() for one layer and the destruction of the presenter it retires, as
 * swapchain re-creation requires.
 *
 * Images are wrapped zero-copy by default and the call fails with -EXDEV if
 * Metal cannot alias a slab. Setting MACRDNA_WSI_ALLOW_STAGED=1 in the
 * environment permits a staged copy fallback instead (all_zero_copy then
 * reports false).
 *
 * Unless MACRDNA_WSI_STATS_SHM=0 is set while no presenter is active, a
 * per-process POSIX shared-memory telemetry ring (struct macrdna_wsi_shm_stats)
 * is exported at MACRDNA_WSI_SHM_FMT and unlinked when the last presenter is
 * destroyed.
 */
int macrdna_wsi_metal_create(const void *ca_metal_layer,
                             const struct macrdna_wsi_image_desc *images, uint32_t image_count,
                             uint32_t present_mode, macrdna_wsi_wait_fence_fn wait_fn,
                             macrdna_wsi_release_image_fn release_fn, void *cb_ctx,
                             struct macrdna_wsi_metal **out_wsi);

/*
 * Queue image_index for presentation once fence_token is signalled.
 * FIFO/IMMEDIATE block while image_count frames are already queued.
 * Returns -EINVAL for a bad index and -ESHUTDOWN once the presenter is being
 * destroyed or has been retired by a replacement; producers blocked at that
 * moment return -ESHUTDOWN too, and destroy() waits for every thread still
 * inside present() before it frees wsi.
 */
int macrdna_wsi_metal_present(struct macrdna_wsi_metal *wsi, uint32_t image_index,
                              uint64_t fence_token);

int macrdna_wsi_metal_get_stats(const struct macrdna_wsi_metal *wsi, struct macrdna_wsi_stats *out);

/*
 * Strict reverse teardown: discard unstarted frames (release_fn each), join
 * the worker, wait for producers still inside present() and for in-flight GPU
 * work, release textures and pipelines, destroy the slab-wrapping buffers,
 * then the Metal context. The slabs themselves remain owned by the caller.
 * wsi may be NULL, or a presenter that a replacement create() already
 * retired.
 */
void macrdna_wsi_metal_destroy(struct macrdna_wsi_metal *wsi);

#ifdef __cplusplus
}
#endif

#endif /* MACRDNA_WSI_METAL_H */
