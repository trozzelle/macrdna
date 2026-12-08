/*
 * macrdna: macrdna_slab_pool.h
 *
 * Stateful DART Slab Pool module: best-fit suballocator with split/coalesce,
 * dynamic slab growth through an injected slab-backing adapter, VA->slab
 * translation, DMA address-width checks, stats, and clean teardown.
 *
 * Zero mac_linuxgpu or TinyGPU dependencies so the full allocator interface
 * can be tested offline under ASan/UBSan.
 */
#ifndef MACRDNA_SLAB_POOL_H
#define MACRDNA_SLAB_POOL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MACRDNA_SLAB_PAGE_SIZE     16384ULL
#define MACRDNA_SLAB_MAX_SLABS     24u
#define MACRDNA_SLAB_MAX_SEGMENTS  32u

struct macrdna_slab_segment {
	uint64_t iova;
	uint64_t len;
};

struct macrdna_slab_backing {
	uint8_t *cpu_base;
	size_t   size;
	int      shm_fd;
	size_t   nsegments;
	struct macrdna_slab_segment segments[MACRDNA_SLAB_MAX_SEGMENTS];
};

/*
 * Slab-backing adapter seam.
 * Production adapter uses TinyGPU server's CMD_MAP_SYSMEM_FD; offline tests
 * supply a POSIX shm_open + mmap adapter.
 */
struct macrdna_slab_allocator_ops {
	void *ctx;
	/*
	 * Allocate a new slab of at least requested_bytes (page-aligned,
	 * >= 2 * page_size). On success returns 0 and fills *out with a mapped
	 * cpu_base, size, shm_fd (>= 0), and 1..MACRDNA_SLAB_MAX_SEGMENTS
	 * contiguous-in-VA DMA segments. Ownership transfers to the pool.
	 * Calls to alloc_slab are serialized by the pool.
	 */
	int  (*alloc_slab)(void *ctx, size_t requested_bytes,
			   struct macrdna_slab_backing *out);
	/*
	 * Optional custom slab releaser. If NULL, the pool unmaps cpu_base
	 * with munmap(cpu_base, size) and closes shm_fd (>= 0).
	 */
	void (*release_slab)(void *ctx, const struct macrdna_slab_backing *slab);
};

struct macrdna_slab_pool_config {
	size_t initial_slabs;   /* slabs to pre-allocate on create (0 => 4) */
	size_t max_slabs;       /* ceiling on dynamic growth (0 => initial_slabs) */
	size_t slab_size_bytes; /* default slab size (0 => 64 MiB) */
	size_t page_size;       /* power-of-two granularity (0 => 16 KiB) */
	bool   verbose;         /* emit stderr diagnostics on slab add / OOM */
};

struct macrdna_slab_pool_stats {
	uint64_t pool_bytes;
	uint64_t used_bytes;
	uint64_t peak_bytes;
	uint64_t alloc_count;
	uint64_t free_count;
	size_t   slab_count;
	size_t   max_slab_count;
	uint64_t max_iova_end;
};

struct macrdna_slab_pool;

int  macrdna_slab_pool_create(const struct macrdna_slab_pool_config *cfg,
			     const struct macrdna_slab_allocator_ops *ops,
			     struct macrdna_slab_pool **out);
void macrdna_slab_pool_destroy(struct macrdna_slab_pool *pool);

int  macrdna_slab_pool_alloc(struct macrdna_slab_pool *pool, size_t size,
			    void **cpu_addr, uint64_t *iova);
int  macrdna_slab_pool_free(struct macrdna_slab_pool *pool, void *cpu_addr);

int  macrdna_slab_pool_va_to_slab(struct macrdna_slab_pool *pool, const void *va,
				 uint32_t *slab_id, uint64_t *slab_off,
				 uint64_t *slab_rem);
int  macrdna_slab_pool_slab_fd(struct macrdna_slab_pool *pool, uint32_t slab_id,
			      size_t *slab_size);
int  macrdna_slab_pool_supports_bits(struct macrdna_slab_pool *pool,
				    unsigned int bits);
void macrdna_slab_pool_get_stats(struct macrdna_slab_pool *pool,
				struct macrdna_slab_pool_stats *out);

#ifdef __cplusplus
}
#endif

#endif /* MACRDNA_SLAB_POOL_H */
