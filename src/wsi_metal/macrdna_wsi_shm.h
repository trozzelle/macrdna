/*
 * macrdna: macrdna_wsi_shm.h
 *
 * Pure-C11/C++ layout contract for the per-process POSIX shared-memory WSI
 * telemetry ring exported by libmacrdna_wsi_metal.dylib.
 *
 * Zero Objective-C or Metal dependencies so external C, C++, and Python
 * profilers can map and read the layout identically on arm64 and x86_64.
 */
#ifndef MACRDNA_WSI_SHM_H
#define MACRDNA_WSI_SHM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MACRDNA_WSI_SHM_MAGIC 0x4D575349u /* "MWSI" */
#define MACRDNA_WSI_SHM_VERSION 1u
#define MACRDNA_WSI_SHM_RING_LEN 1024u
#define MACRDNA_WSI_SHM_FMT "/macrdna_wsi_stats_%d"

/*
 * Process-wide WSI frame telemetry published at MACRDNA_WSI_SHM_FMT while at
 * least one presenter is alive (disabled when MACRDNA_WSI_STATS_SHM=0).
 *
 * Header seqlock protocol: `generation` is even while the geometry header
 * (width, height, present_mode, all_zero_copy) is stable, odd while being
 * rewritten, and advances by 2 on each presenter attach. Readers spin while
 * odd, read fields with acquire semantics, re-read `generation`, and retry on
 * mismatch.
 *
 * Ring reader protocol: `present_ns[ring_head % MACRDNA_WSI_SHM_RING_LEN]` is
 * written before `ring_head` and `frames_presented` are advanced with release
 * semantics. Timestamps use clock_gettime_nsec_np(CLOCK_UPTIME_RAW).
 */
struct macrdna_wsi_shm_stats {
	uint32_t magic;
	uint32_t version;
	uint32_t pid;
	uint32_t generation;
	uint32_t width;
	uint32_t height;
	uint32_t present_mode;
	uint32_t all_zero_copy;
	uint64_t frames_enqueued;
	uint64_t frames_presented;
	uint64_t frames_dropped;
	uint64_t fence_timeouts;
	uint64_t drawable_misses;
	uint64_t ring_head;
	uint64_t present_ns[MACRDNA_WSI_SHM_RING_LEN];
};

#ifdef __cplusplus
#define MACRDNA_WSI_SHM_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#define MACRDNA_WSI_SHM_ALIGNOF(type) alignof(type)
#else
#define MACRDNA_WSI_SHM_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#define MACRDNA_WSI_SHM_ALIGNOF(type) _Alignof(type)
#endif

MACRDNA_WSI_SHM_STATIC_ASSERT(MACRDNA_WSI_SHM_ALIGNOF(struct macrdna_wsi_shm_stats) == 8u,
                              "macrdna_wsi_shm_stats alignment");
MACRDNA_WSI_SHM_STATIC_ASSERT(offsetof(struct macrdna_wsi_shm_stats, magic) == 0u, "magic offset");
MACRDNA_WSI_SHM_STATIC_ASSERT(offsetof(struct macrdna_wsi_shm_stats, version) == 4u,
                              "version offset");
MACRDNA_WSI_SHM_STATIC_ASSERT(offsetof(struct macrdna_wsi_shm_stats, pid) == 8u, "pid offset");
MACRDNA_WSI_SHM_STATIC_ASSERT(offsetof(struct macrdna_wsi_shm_stats, generation) == 12u,
                              "generation offset");
MACRDNA_WSI_SHM_STATIC_ASSERT(offsetof(struct macrdna_wsi_shm_stats, width) == 16u, "width offset");
MACRDNA_WSI_SHM_STATIC_ASSERT(offsetof(struct macrdna_wsi_shm_stats, height) == 20u,
                              "height offset");
MACRDNA_WSI_SHM_STATIC_ASSERT(offsetof(struct macrdna_wsi_shm_stats, present_mode) == 24u,
                              "present_mode offset");
MACRDNA_WSI_SHM_STATIC_ASSERT(offsetof(struct macrdna_wsi_shm_stats, all_zero_copy) == 28u,
                              "all_zero_copy offset");
MACRDNA_WSI_SHM_STATIC_ASSERT(offsetof(struct macrdna_wsi_shm_stats, frames_enqueued) == 32u,
                              "frames_enqueued offset");
MACRDNA_WSI_SHM_STATIC_ASSERT(offsetof(struct macrdna_wsi_shm_stats, frames_presented) == 40u,
                              "frames_presented offset");
MACRDNA_WSI_SHM_STATIC_ASSERT(offsetof(struct macrdna_wsi_shm_stats, frames_dropped) == 48u,
                              "frames_dropped offset");
MACRDNA_WSI_SHM_STATIC_ASSERT(offsetof(struct macrdna_wsi_shm_stats, fence_timeouts) == 56u,
                              "fence_timeouts offset");
MACRDNA_WSI_SHM_STATIC_ASSERT(offsetof(struct macrdna_wsi_shm_stats, drawable_misses) == 64u,
                              "drawable_misses offset");
MACRDNA_WSI_SHM_STATIC_ASSERT(offsetof(struct macrdna_wsi_shm_stats, ring_head) == 72u,
                              "ring_head offset");
MACRDNA_WSI_SHM_STATIC_ASSERT(offsetof(struct macrdna_wsi_shm_stats, present_ns) == 80u,
                              "present_ns offset");
MACRDNA_WSI_SHM_STATIC_ASSERT(sizeof(struct macrdna_wsi_shm_stats) == 8272u,
                              "macrdna_wsi_shm_stats size");
MACRDNA_WSI_SHM_STATIC_ASSERT(sizeof(struct macrdna_wsi_shm_stats) <= 16384u,
                              "macrdna_wsi_shm_stats must fit in one 16 KiB page");

#ifdef __cplusplus
}
#endif

#endif /* MACRDNA_WSI_SHM_H */
