/*
 * Offline ASan/UBSan test suite for PR 3-1:
 *   - 24-slab DART pool growth & 12x128 MiB gaming ceiling constants
 *   - AMDGPU_INFO_MEMORY GTT heap clamping via mlg_lx_frame/reply parsing
 */
#include "macrdna_slab_pool.h"
#include "macrdnad_gaming.h"

#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static uint64_t g_iova = 0x10000000ULL;

static int alloc_small_slab(void *ctx, size_t req, struct macrdna_slab_backing *out)
{
	(void)ctx;
	char name[64];
	static unsigned seq = 0;
	snprintf(name, sizeof(name), "/macrdna_gslab_%d_%u", (int)getpid(), ++seq);
	int fd = shm_open(name, O_CREAT | O_RDWR | O_EXCL, 0600);
	if (fd < 0)
		return -1;
	shm_unlink(name);
	if (ftruncate(fd, (off_t)req) != 0) {
		close(fd);
		return -1;
	}
	void *p = mmap(NULL, req, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED) {
		close(fd);
		return -1;
	}
	out->cpu_base = (uint8_t *)p;
	out->size = req;
	out->shm_fd = fd;
	out->nsegments = 1;
	out->segments[0].iova = g_iova;
	out->segments[0].len  = req;
	g_iova += req;
	return 0;
}

static void test_24_slab_growth_and_gaming_constants(void)
{
	assert(MACRDNA_SLAB_MAX_SLABS == 24u);
	assert((uint64_t)MACRDNA_GAMING_MAX_SLAB_COUNT * MACRDNA_GAMING_SLAB_SIZE_BYTES ==
	       (1536ULL << 20));
	assert((uint64_t)MACRDNA_GAMING_MAX_SLAB_COUNT * MACRDNA_GAMING_SLAB_SIZE_BYTES <=
	       MACRDNA_DART_SAFE_CEILING_BYTES);

	struct macrdna_slab_pool_config cfg = {
		.initial_slabs   = 2,
		.max_slabs       = 24,
		.slab_size_bytes = 64ULL << 10, /* 64 KiB test slabs */
		.page_size       = 16384ULL,
	};
	struct macrdna_slab_allocator_ops ops = { .alloc_slab = alloc_small_slab };
	struct macrdna_slab_pool *pool = NULL;
	assert(macrdna_slab_pool_create(&cfg, &ops, &pool) == 0);

	void *ptrs[20];
	for (int i = 0; i < 20; i++) {
		uint64_t iova = 0;
		assert(macrdna_slab_pool_alloc(pool, 64ULL << 10, &ptrs[i], &iova) == 0);
	}
	struct macrdna_slab_pool_stats st;
	macrdna_slab_pool_get_stats(pool, &st);
	assert(st.slab_count == 20u);

	for (int i = 0; i < 20; i++)
		assert(macrdna_slab_pool_free(pool, ptrs[i]) == 0);
	macrdna_slab_pool_destroy(pool);
	printf("[PASS] 24_slab_growth_and_gaming_constants\n");
}

static void test_amdgpu_info_memory_clamping(void)
{
	/* Build a realistic 64-byte mlg_lx_frame + 1 segment (24 B) + 32-byte drm_amdgpu_info */
	uint8_t req_frame[64 + 24 + 32];
	memset(req_frame, 0, sizeof(req_frame));

	uint32_t magic = 0x58474C4Du;
	uint16_t ver = 1, hbytes = 64;
	uint32_t total = sizeof(req_frame);
	uint32_t cmd = MACRDNA_DRM_IOCTL_AMDGPU_INFO;
	uint64_t arg_va = 0x70000000ULL;
	uint32_t nsegs = 1;
	memcpy(req_frame + 0,  &magic, 4);
	memcpy(req_frame + 4,  &ver, 2);
	memcpy(req_frame + 6,  &hbytes, 2);
	memcpy(req_frame + 8,  &total, 4);
	memcpy(req_frame + 12, &cmd, 4);
	memcpy(req_frame + 16, &arg_va, 8);
	memcpy(req_frame + 24, &nsegs, 4);

	/* Segment 0 at offset 64 */
	uint32_t seg_size = 32, seg_dir = 1, seg_off = 88;
	memcpy(req_frame + 64 + 0,  &arg_va, 8);
	memcpy(req_frame + 64 + 8,  &seg_size, 4);
	memcpy(req_frame + 64 + 12, &seg_dir, 4);
	memcpy(req_frame + 64 + 16, &seg_off, 4);

	/* drm_amdgpu_info at offset 88: query at +12 = AMDGPU_INFO_MEMORY (0x19) */
	uint32_t query = MACRDNA_AMDGPU_QUERY_MEMORY;
	memcpy(req_frame + 88 + 12, &query, 4);

	assert(macrdnad_gaming_is_amdgpu_mem_info_req(cmd, req_frame, sizeof(req_frame)));

	/* Build a 24-byte mlg_lx_reply + 96-byte memory_info reporting bogus 32 GiB GTT */
	uint8_t rep_frame[24 + sizeof(struct macrdna_gaming_memory_info)];
	memset(rep_frame, 0, sizeof(rep_frame));
	struct macrdna_gaming_memory_info mem = {0};
	mem.vram.total_heap_size      = 32ULL << 30;
	mem.vram.usable_heap_size     = 32ULL << 30;
	mem.gtt.total_heap_size       = 32ULL << 30;
	mem.gtt.usable_heap_size      = 32ULL << 30;
	mem.gtt.max_allocation        = 16ULL << 30;
	mem.gtt.heap_usage            = 64ULL << 20;
	memcpy(rep_frame + 24, &mem, sizeof(mem));

	uint64_t ceiling = 1536ULL << 20;
	uint64_t dart_used = 256ULL << 20;
	assert(macrdnad_gaming_clamp_ioctl_reply(cmd, req_frame, sizeof(req_frame),
						 rep_frame, sizeof(rep_frame),
						 ceiling, dart_used));

	memcpy(&mem, rep_frame + 24, sizeof(mem));
	assert(mem.vram.total_heap_size == (32ULL << 30)); /* VRAM untouched */
	assert(mem.gtt.total_heap_size  == ceiling);
	assert(mem.gtt.usable_heap_size == ceiling);
	assert(mem.gtt.max_allocation   == ceiling);
	assert(mem.gtt.heap_usage       == dart_used);

	/* Non-memory query must not be modified */
	uint32_t other_q = 0x16u;
	memcpy(req_frame + 88 + 12, &other_q, 4);
	assert(!macrdnad_gaming_is_amdgpu_mem_info_req(cmd, req_frame, sizeof(req_frame)));
	assert(!macrdnad_gaming_clamp_ioctl_reply(cmd, req_frame, sizeof(req_frame),
						  rep_frame, sizeof(rep_frame),
						  ceiling, dart_used));
	printf("[PASS] amdgpu_info_memory_clamping\n");
}

int main(void)
{
	test_24_slab_growth_and_gaming_constants();
	test_amdgpu_info_memory_clamping();
	printf("ALL MACRDNA GAMING DRM SUITES PASSED (2/2)\n");
	return 0;
}
