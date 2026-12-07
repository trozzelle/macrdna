/*
 * macrdna Stage 2a: macrdna_metal_hsa.h
 *
 * Header-only HSA adapter for libmacrdna_metal.
 *
 * Allocates 16 KiB-rounded host pool memory via caller-supplied HSA pool
 * function pointers (using uint64_t pool_handle matching
 * hsa_amd_memory_pool_t.handle), wraps the mapping into a zero-copy Apple
 * Silicon MTLBuffer with r9700_gpuva == (uint64_t)(uintptr_t)cpu_ptr (macrdna
 * Path 2 CPU VA == GPU VA invariant), and rolls back cleanly with zero leaks
 * on any failure.
 *
 * Zero mandatory compile-time or link-time dependency on ROCm/HSA headers.
 * If the caller has already included <hsa/hsa_ext_amd.h>, the convenience
 * wrapper macrdna_metal_hsa_pool_alloc() is also provided.
 */
#ifndef MACRDNA_METAL_HSA_H
#define MACRDNA_METAL_HSA_H

#include "macrdna_metal.h"

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

struct macrdna_metal_hsa_fns {
	int (*pool_allocate)(uint64_t pool_handle, size_t size, uint32_t flags, void **ptr);
	int (*pool_free)(void *ptr);
};

struct macrdna_metal_hsa_backing {
	int (*pool_free)(void *ptr);
};

static inline void macrdna_metal_hsa_backing_free_(void *backing_ctx,
						  void *cpu_ptr,
						  size_t size)
{
	struct macrdna_metal_hsa_backing *closure =
		(struct macrdna_metal_hsa_backing *)backing_ctx;
	(void)size;
	if (closure) {
		if (closure->pool_free && cpu_ptr)
			(void)closure->pool_free(cpu_ptr);
		free(closure);
	}
}

/*
 * Allocate `size` bytes (rounded up to MACRDNA_METAL_PAGE_SIZE) from an HSA
 * host memory pool and wrap it into a macrdna_metal_buf_t.
 *
 * Returns 0 on success or negative errno (-EINVAL, -ENOMEM, -EXDEV, ...).
 * On any error, the HSA allocation and internal closure are freed immediately.
 */
static inline int macrdna_metal_hsa_alloc(macrdna_metal_ctx_t *ctx,
					 const struct macrdna_metal_hsa_fns *fns,
					 uint64_t host_pool_handle,
					 size_t size,
					 uint32_t metal_flags,
					 macrdna_metal_buf_t **out_buf)
{
	const size_t page_mask = (size_t)(MACRDNA_METAL_PAGE_SIZE - 1u);
	size_t aligned;
	struct macrdna_metal_hsa_backing *closure;
	void *cpu_ptr = NULL;
	int rc;

	if (out_buf)
		*out_buf = NULL;

	if (!ctx || !fns || !fns->pool_allocate || !fns->pool_free ||
	    !out_buf || size == 0u || size > SIZE_MAX - page_mask) {
		return -EINVAL;
	}

	aligned = (size + page_mask) & ~page_mask;

	closure = (struct macrdna_metal_hsa_backing *)malloc(sizeof(*closure));
	if (!closure)
		return -ENOMEM;
	closure->pool_free = fns->pool_free;

	if (fns->pool_allocate(host_pool_handle, aligned, 0u, &cpu_ptr) != 0 ||
	    !cpu_ptr) {
		free(closure);
		return -ENOMEM;
	}

	rc = macrdna_metal_buf_wrap(ctx,
				   cpu_ptr,
				   (uint64_t)(uintptr_t)cpu_ptr,
				   aligned,
				   metal_flags,
				   macrdna_metal_hsa_backing_free_,
				   closure,
				   out_buf);
	if (rc != 0) {
		(void)fns->pool_free(cpu_ptr);
		free(closure);
		return rc;
	}

	return 0;
}

#if defined(HSA_EXT_AMD_H) || defined(HSA_RUNTIME_INC_HSA_EXT_AMD_H)

static inline int macrdna_metal_hsa_direct_pool_allocate_(uint64_t pool_handle,
							 size_t size,
							 uint32_t flags,
							 void **ptr)
{
	hsa_amd_memory_pool_t pool;
	pool.handle = pool_handle;
	return (hsa_amd_memory_pool_allocate(pool, size, flags, ptr) == HSA_STATUS_SUCCESS)
		   ? 0
		   : -ENOMEM;
}

static inline int macrdna_metal_hsa_direct_pool_free_(void *ptr)
{
	return (hsa_amd_memory_pool_free(ptr) == HSA_STATUS_SUCCESS) ? 0 : -EIO;
}

static inline int macrdna_metal_hsa_pool_alloc(macrdna_metal_ctx_t *ctx,
					      hsa_amd_memory_pool_t pool,
					      size_t size,
					      uint32_t metal_flags,
					      macrdna_metal_buf_t **out_buf)
{
	const struct macrdna_metal_hsa_fns fns = {
		macrdna_metal_hsa_direct_pool_allocate_,
		macrdna_metal_hsa_direct_pool_free_,
	};
	return macrdna_metal_hsa_alloc(ctx, &fns, pool.handle, size, metal_flags, out_buf);
}

#endif /* HSA_EXT_AMD_H || HSA_RUNTIME_INC_HSA_EXT_AMD_H */

#ifdef __cplusplus
}
#endif

#endif /* MACRDNA_METAL_HSA_H */
