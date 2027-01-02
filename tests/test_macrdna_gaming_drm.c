/*
 * Offline ASan/UBSan test suite for the gaming DRM stack:
 *   - 24-slab DART pool growth and the 12x128 MiB gaming ceiling constants
 *   - slab pool geometry shared by macrdnad's GTT ceiling and the pool itself
 *   - AMDGPU_INFO_MEMORY / VRAM_GTT / GTT_USAGE clamping, on request frames
 *     encoded by libmlg_drm and applied back by its reply decoder
 *   - macrdna_mlg_sync_file_watch() through libmlg_drm and a mock driver:
 *     synchronous import, wake byte, timeout EOF, EINTR/EAGAIN/device errors,
 *     early reader close, a driver restart, and many watches sharing one wait
 */
#include "macrdna_mlg_ext.h"
#include "macrdna_slab_pool.h"
#include "macrdnad_gaming.h"
#include "mlg_drm.h"
#include "mlg_uapi.h"

#include <rt/lx_abi.h>
#include <linux/sync_file.h>

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define CHECK(c)                                                                                   \
	do {                                                                                       \
		if (!(c)) {                                                                        \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c);      \
			abort();                                                                   \
		}                                                                                  \
	} while (0)

/* The daemon's local copies of the UAPI layouts and IDs must match the UAPI. */
_Static_assert(AMDGPU_INFO_GTT_USAGE == MACRDNA_AMDGPU_QUERY_GTT_USAGE, "AMDGPU_INFO_GTT_USAGE");
_Static_assert(AMDGPU_INFO_VRAM_GTT == MACRDNA_AMDGPU_QUERY_VRAM_GTT, "AMDGPU_INFO_VRAM_GTT");
_Static_assert(AMDGPU_INFO_MEMORY == MACRDNA_AMDGPU_QUERY_MEMORY, "AMDGPU_INFO_MEMORY");
_Static_assert(DRM_IOCTL_AMDGPU_INFO == MACRDNA_DRM_IOCTL_AMDGPU_INFO, "DRM_IOCTL_AMDGPU_INFO");
_Static_assert(sizeof(struct drm_amdgpu_memory_info) == sizeof(struct macrdna_gaming_memory_info),
               "drm_amdgpu_memory_info");
_Static_assert(offsetof(struct drm_amdgpu_memory_info, gtt) ==
                       offsetof(struct macrdna_gaming_memory_info, gtt),
               "drm_amdgpu_memory_info.gtt");
_Static_assert(sizeof(struct drm_amdgpu_heap_info) == sizeof(struct macrdna_gaming_heap),
               "drm_amdgpu_heap_info");
_Static_assert(sizeof(struct drm_amdgpu_info_vram_gtt) == sizeof(struct macrdna_gaming_vram_gtt),
               "drm_amdgpu_info_vram_gtt");
_Static_assert(offsetof(struct drm_amdgpu_info_vram_gtt, gtt_size) ==
                       offsetof(struct macrdna_gaming_vram_gtt, gtt_size),
               "drm_amdgpu_info_vram_gtt.gtt_size");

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
	out->segments[0].len = req;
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
		.initial_slabs = 2,
		.max_slabs = 24,
		.slab_size_bytes = 64ULL << 10, /* 64 KiB test slabs */
		.page_size = 16384ULL,
	};
	struct macrdna_slab_allocator_ops ops = {.alloc_slab = alloc_small_slab};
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

/* ------------------------------------------------------------------------- */
/* Slab pool geometry                                                        */
/* ------------------------------------------------------------------------- */

static void test_slab_pool_geometry(void)
{
	static const struct {
		size_t count, max, size;
		size_t want_initial, want_max, want_size;
	} cases[] = {
		{0, 0, 1, 4, 4, 32768}, /* 0 means 4; a sliver is two pages */
		{3, 0, 20000, 3, 3,
	         32768}, /* max defaults to the count; sizes round up to a page */
		{2, 1, 50000, 2, 2, 65536},    /* max is raised to the count */
		{30, 0, 16384, 24, 24, 32768}, /* both are capped at MACRDNA_SLAB_MAX_SLABS */
		{1, 100, 65536, 1, 24, 65536}, /* growth headroom is capped as well */
		{24, 24, 40000, 24, 24, 49152},
	};
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		struct macrdnad_gaming_pool_geometry g;
		CHECK(macrdnad_gaming_resolve_pool(cases[i].count, cases[i].max, cases[i].size,
		                                   &g));
		CHECK(g.initial_slabs == cases[i].want_initial);
		CHECK(g.max_slabs == cases[i].want_max);
		CHECK(g.slab_size_bytes == cases[i].want_size);
		CHECK(g.ceiling_bytes == (uint64_t)g.max_slabs * g.slab_size_bytes);

		/* The real pool, configured the way macrdna_bridge_open() configures it, agrees. */
		size_t count = cases[i].count ? cases[i].count : 4;
		struct macrdna_slab_pool_config cfg = {
			.initial_slabs = count,
			.max_slabs = cases[i].max ? cases[i].max : count,
			.slab_size_bytes = cases[i].size,
			.page_size = MACRDNA_SLAB_PAGE_SIZE,
		};
		struct macrdna_slab_allocator_ops ops = {.alloc_slab = alloc_small_slab};
		struct macrdna_slab_pool *pool = NULL;
		CHECK(macrdna_slab_pool_create(&cfg, &ops, &pool) == 0);
		struct macrdna_slab_pool_stats st;
		macrdna_slab_pool_get_stats(pool, &st);
		CHECK(st.slab_count == g.initial_slabs);
		CHECK(st.max_slab_count == g.max_slabs);
		CHECK(st.pool_bytes == (uint64_t)g.initial_slabs * g.slab_size_bytes);
		CHECK(g.ceiling_bytes ==
		      (uint64_t)st.max_slab_count * (st.pool_bytes / st.slab_count));
		macrdna_slab_pool_destroy(pool);
	}

	struct macrdnad_gaming_pool_geometry g;
	CHECK(macrdnad_gaming_resolve_pool(0, 0, 0, &g));
	CHECK(g.initial_slabs == 4 && g.max_slabs == 4 && g.slab_size_bytes == (64ULL << 20));
	CHECK(g.ceiling_bytes == (256ULL << 20));
	CHECK(macrdnad_gaming_resolve_pool(MACRDNA_GAMING_SLAB_COUNT, MACRDNA_GAMING_MAX_SLAB_COUNT,
	                                   MACRDNA_GAMING_SLAB_SIZE_BYTES, &g));
	CHECK(g.ceiling_bytes ==
	      (uint64_t)MACRDNA_GAMING_MAX_SLAB_COUNT * MACRDNA_GAMING_SLAB_SIZE_BYTES);
	CHECK(g.ceiling_bytes == (1536ULL << 20));
	CHECK(macrdnad_gaming_resolve_pool(8, 16, 64ULL << 20, &g) &&
	      g.ceiling_bytes == (1024ULL << 20));

	/* A slab size or ceiling that does not fit in 64 bits is refused and leaves *out alone. */
	struct macrdnad_gaming_pool_geometry sentinel = {7, 8, 9, 10};
	g = sentinel;
	CHECK(!macrdnad_gaming_resolve_pool(1, 1, SIZE_MAX, &g));
	CHECK(!macrdnad_gaming_resolve_pool(1, 24, (size_t)1 << 60, &g));
	CHECK(memcmp(&g, &sentinel, sizeof(g)) == 0);
	CHECK(macrdnad_gaming_resolve_pool(1, 1, (size_t)1 << 62, &g) &&
	      g.ceiling_bytes == (1ULL << 62));
	CHECK(!macrdnad_gaming_resolve_pool(1, 1, 1, NULL));

	/* --slab-mib: whole MiB that fit in size_t, nothing else. */
	size_t bytes = 123;
	CHECK(macrdnad_gaming_parse_mib("64", &bytes) && bytes == (64ULL << 20));
	CHECK(macrdnad_gaming_parse_mib("0x10", &bytes) && bytes == (16ULL << 20));
	CHECK(macrdnad_gaming_parse_mib("0", &bytes) && bytes == 0);
	CHECK(macrdnad_gaming_parse_mib("17592186044415", &bytes) &&
	      bytes == ((SIZE_MAX >> 20) << 20));
	bytes = 123;
	CHECK(!macrdnad_gaming_parse_mib("17592186044416", &bytes)); /* 2^44 MiB is 2^64 bytes */
	CHECK(!macrdnad_gaming_parse_mib("99999999999999999999999", &bytes));
	CHECK(!macrdnad_gaming_parse_mib("", &bytes));
	CHECK(!macrdnad_gaming_parse_mib("abc", &bytes));
	CHECK(!macrdnad_gaming_parse_mib("12x", &bytes));
	CHECK(!macrdnad_gaming_parse_mib("-1", &bytes));
	CHECK(!macrdnad_gaming_parse_mib("+7", &bytes));
	CHECK(!macrdnad_gaming_parse_mib(" 7", &bytes));
	CHECK(!macrdnad_gaming_parse_mib(NULL, &bytes));
	CHECK(bytes == 123);
	printf("[PASS] slab_pool_geometry\n");
}

/* ------------------------------------------------------------------------- */
/* AMDGPU_INFO reply clamping                                                 */
/* ------------------------------------------------------------------------- */

#define MIB(n) ((uint64_t)(n) << 20)
#define GIB(n) ((uint64_t)(n) << 30)

struct info_call {
	uint8_t frame[1024];
	size_t frame_len;
	uint8_t reply[1024];
	size_t reply_len;
};

/* The request frame mlg_ioctl() sends for DRM_IOCTL_AMDGPU_INFO with argument block arg. */
static void encode_info(struct info_call *c, struct drm_amdgpu_info *arg)
{
	struct mlg_lx_span spans[8];
	uint32_t n = 0;
	uint64_t timeout_va = 0, out_bytes = 0;
	CHECK(mlg_lx_describe(MLG_LX_DEV_RENDER, DRM_IOCTL_AMDGPU_INFO, (uint64_t)(uintptr_t)arg,
	                      spans, 8, &n, &timeout_va) == 0);
	long len = mlg_lx_encode(DRM_IOCTL_AMDGPU_INFO, (uint64_t)(uintptr_t)arg, spans, n, 0, 0,
	                         c->frame, sizeof(c->frame), &out_bytes);
	CHECK(len > 0);
	c->frame_len = (size_t)len;
	CHECK(mlg_lx_frame_check(c->frame, c->frame_len, DRM_IOCTL_AMDGPU_INFO, &out_bytes) == 0);
}

/* The reply the driver sends once it has written its answer into the client's
 * memory: the header, then the bytes of every OUT segment back to back. */
static void build_reply(struct info_call *c)
{
	struct mlg_lx_frame head;
	memcpy(&head, c->frame, sizeof(head));
	uint8_t *p = c->reply + sizeof(struct mlg_lx_reply);
	uint32_t outs = 0;
	for (uint32_t i = 0; i < head.nsegs; i++) {
		struct mlg_lx_segment seg;
		memcpy(&seg, c->frame + sizeof(head) + i * sizeof(seg), sizeof(seg));
		if (!(seg.dir & MLG_LX_SEG_OUT))
			continue;
		CHECK((size_t)(p - c->reply) + seg.size <= sizeof(c->reply));
		memcpy(p, (const void *)(uintptr_t)seg.va, seg.size);
		p += seg.size;
		outs++;
	}
	struct mlg_lx_reply rh = {
		.magic = MLG_LX_REPLY_MAGIC,
		.version = MLG_LX_VERSION,
		.header_bytes = sizeof(rh),
		.total_bytes = (uint32_t)(p - c->reply),
		.out_segments = outs,
	};
	memcpy(c->reply, &rh, sizeof(rh));
	c->reply_len = (size_t)(p - c->reply);
}

/* Overwrite the client memory of every OUT segment, as a reply is about to refill it. */
static void poison_out_segments(const struct info_call *c)
{
	struct mlg_lx_frame head;
	memcpy(&head, c->frame, sizeof(head));
	for (uint32_t i = 0; i < head.nsegs; i++) {
		struct mlg_lx_segment seg;
		memcpy(&seg, c->frame + sizeof(head) + i * sizeof(seg), sizeof(seg));
		if (seg.dir & MLG_LX_SEG_OUT)
			memset((void *)(uintptr_t)seg.va, 0xEE, seg.size);
	}
}

/*
 * One AMDGPU_INFO call as the daemon sees it: encode the request, build the
 * driver's reply from the client memory the "kernel" filled in, clamp it by
 * the synchronous path (request frame in hand) and by the asynchronous one
 * (target found at request time, reply clamped later), require the two to
 * agree, and apply the reply back with libmlg_drm's decoder so the caller can
 * read what the client would see. Returns whether the reply was clamped.
 */
static bool info_roundtrip(struct drm_amdgpu_info *arg, uint64_t ceiling, uint64_t used)
{
	struct info_call c;
	encode_info(&c, arg);
	build_reply(&c);

	struct info_call async = c;
	bool sync_clamped = macrdnad_gaming_clamp_ioctl_reply(
		DRM_IOCTL_AMDGPU_INFO, c.frame, c.frame_len, c.reply, c.reply_len, ceiling, used);
	struct macrdnad_gaming_info_target target;
	bool found = macrdnad_gaming_find_info_target(DRM_IOCTL_AMDGPU_INFO, async.frame,
	                                              async.frame_len, &target);
	CHECK(found == (target.query != 0));
	bool async_clamped = found && macrdnad_gaming_clamp_info_reply(
					      &target, async.reply, async.reply_len, ceiling, used);
	CHECK(sync_clamped == async_clamped);
	CHECK(c.reply_len == async.reply_len && memcmp(c.reply, async.reply, c.reply_len) == 0);

	poison_out_segments(&c);
	int64_t result = -1;
	CHECK(mlg_lx_apply_reply(c.frame, c.frame_len, c.reply, c.reply_len, &result) == 0);
	CHECK(result == 0);
	return sync_clamped;
}

static bool info_query(uint32_t query, void *result, uint32_t return_size, uint64_t ceiling,
                       uint64_t used)
{
	struct drm_amdgpu_info req = {
		.return_pointer = (uintptr_t)result,
		.return_size = return_size,
		.query = query,
	};
	return info_roundtrip(&req, ceiling, used);
}

static void test_amdgpu_info_memory_clamping(void)
{
	const uint64_t ceiling = MIB(1536), used = MIB(256);
	struct drm_amdgpu_memory_info mem;
	memset(&mem, 0, sizeof(mem));
	mem.vram.total_heap_size = GIB(32);
	mem.vram.usable_heap_size = GIB(32);
	mem.vram.heap_usage = MIB(100);
	mem.cpu_accessible_vram.total_heap_size = MIB(256);
	mem.gtt.total_heap_size = GIB(32);
	mem.gtt.usable_heap_size = GIB(32);
	mem.gtt.max_allocation = GIB(16);
	mem.gtt.heap_usage = MIB(64);
	CHECK(info_query(AMDGPU_INFO_MEMORY, &mem, sizeof(mem), ceiling, used));
	CHECK(mem.vram.total_heap_size == GIB(32)); /* VRAM and the visible window are untouched */
	CHECK(mem.vram.heap_usage == MIB(100));
	CHECK(mem.cpu_accessible_vram.total_heap_size == MIB(256));
	CHECK(mem.gtt.total_heap_size == ceiling);
	CHECK(mem.gtt.usable_heap_size == ceiling);
	CHECK(mem.gtt.max_allocation == ceiling);
	CHECK(mem.gtt.heap_usage ==
	      used); /* the daemon's real DART usage wins over the smaller report */

	/* Smaller-than-ceiling values are kept; usable and the largest allocation never exceed the total. */
	memset(&mem, 0, sizeof(mem));
	mem.gtt.total_heap_size = MIB(512);
	mem.gtt.usable_heap_size = MIB(800);
	mem.gtt.max_allocation = MIB(600);
	mem.gtt.heap_usage = MIB(100);
	CHECK(info_query(AMDGPU_INFO_MEMORY, &mem, sizeof(mem), ceiling, used));
	CHECK(mem.gtt.total_heap_size == MIB(512));
	CHECK(mem.gtt.usable_heap_size == MIB(512));
	CHECK(mem.gtt.max_allocation == MIB(512));
	CHECK(mem.gtt.heap_usage == used);

	memset(&mem, 0, sizeof(mem));
	mem.gtt.total_heap_size = GIB(8);
	mem.gtt.usable_heap_size = MIB(1024);
	mem.gtt.max_allocation = MIB(512);
	mem.gtt.heap_usage = MIB(300);
	CHECK(info_query(AMDGPU_INFO_MEMORY, &mem, sizeof(mem), ceiling, used));
	CHECK(mem.gtt.total_heap_size == ceiling);
	CHECK(mem.gtt.usable_heap_size == MIB(1024)); /* already below the clamped total: kept */
	CHECK(mem.gtt.max_allocation == MIB(512));
	CHECK(mem.gtt.heap_usage ==
	      MIB(300)); /* the reported usage is above the DART usage: kept */

	/* Usage never exceeds the clamped total, however much the pool reports in use. */
	memset(&mem, 0, sizeof(mem));
	mem.gtt.total_heap_size = MIB(512);
	mem.gtt.heap_usage = GIB(3);
	CHECK(info_query(AMDGPU_INFO_MEMORY, &mem, sizeof(mem), ceiling, MIB(900)));
	CHECK(mem.gtt.heap_usage == MIB(512));

	/* Without a ceiling there is nothing to enforce. */
	memset(&mem, 0, sizeof(mem));
	mem.gtt.total_heap_size = GIB(32);
	CHECK(!info_query(AMDGPU_INFO_MEMORY, &mem, sizeof(mem), 0, used));
	CHECK(mem.gtt.total_heap_size == GIB(32));
	printf("[PASS] amdgpu_info_memory_clamping\n");
}

static void test_amdgpu_info_memory_zero_fields(void)
{
	const uint64_t ceiling = MIB(1536), used = MIB(256);
	struct drm_amdgpu_memory_info mem;

	/* A driver that reports no GTT at all: the total becomes the ceiling, but a
	 * legitimately zero usable size or largest allocation is not inflated. */
	memset(&mem, 0, sizeof(mem));
	mem.vram.total_heap_size = GIB(16);
	CHECK(info_query(AMDGPU_INFO_MEMORY, &mem, sizeof(mem), ceiling, used));
	CHECK(mem.gtt.total_heap_size == ceiling);
	CHECK(mem.gtt.usable_heap_size == 0);
	CHECK(mem.gtt.max_allocation == 0);
	CHECK(mem.gtt.heap_usage == used);
	CHECK(mem.vram.total_heap_size == GIB(16));

	/* A real total with zero usable/largest fields keeps them at zero too. */
	memset(&mem, 0, sizeof(mem));
	mem.gtt.total_heap_size = GIB(4);
	CHECK(info_query(AMDGPU_INFO_MEMORY, &mem, sizeof(mem), ceiling, 0));
	CHECK(mem.gtt.total_heap_size == ceiling);
	CHECK(mem.gtt.usable_heap_size == 0);
	CHECK(mem.gtt.max_allocation == 0);
	CHECK(mem.gtt.heap_usage == 0);
	printf("[PASS] amdgpu_info_memory_zero_fields\n");
}

static void test_amdgpu_info_vram_gtt_clamping(void)
{
	const uint64_t ceiling = MIB(1536);
	struct drm_amdgpu_info_vram_gtt info = {
		.vram_size = GIB(32),
		.vram_cpu_accessible_size = MIB(256),
		.gtt_size = GIB(48),
	};
	CHECK(info_query(AMDGPU_INFO_VRAM_GTT, &info, sizeof(info), ceiling, MIB(256)));
	CHECK(info.vram_size == GIB(32));
	CHECK(info.vram_cpu_accessible_size == MIB(256));
	CHECK(info.gtt_size == ceiling);

	info.gtt_size = MIB(512); /* already below the ceiling: unchanged */
	CHECK(info_query(AMDGPU_INFO_VRAM_GTT, &info, sizeof(info), ceiling, MIB(256)));
	CHECK(info.gtt_size == MIB(512));
	CHECK(info.vram_size == GIB(32));

	info.gtt_size = 0; /* only ever lowered */
	CHECK(info_query(AMDGPU_INFO_VRAM_GTT, &info, sizeof(info), ceiling, MIB(256)));
	CHECK(info.gtt_size == 0);
	printf("[PASS] amdgpu_info_vram_gtt_clamping\n");
}

static void test_amdgpu_info_gtt_usage_clamping(void)
{
	const uint64_t ceiling = MIB(1536);
	uint64_t usage = MIB(64);
	CHECK(info_query(AMDGPU_INFO_GTT_USAGE, &usage, sizeof(usage), ceiling, MIB(256)));
	CHECK(usage == MIB(256)); /* at least what the pool has handed out */

	usage = MIB(300);
	CHECK(info_query(AMDGPU_INFO_GTT_USAGE, &usage, sizeof(usage), ceiling, MIB(100)));
	CHECK(usage == MIB(300));

	usage = GIB(2);
	CHECK(info_query(AMDGPU_INFO_GTT_USAGE, &usage, sizeof(usage), ceiling, MIB(100)));
	CHECK(usage == ceiling);

	usage = MIB(64);
	CHECK(info_query(AMDGPU_INFO_GTT_USAGE, &usage, sizeof(usage), ceiling, GIB(4)));
	CHECK(usage == ceiling);
	printf("[PASS] amdgpu_info_gtt_usage_clamping\n");
}

static void test_amdgpu_info_ineligible_requests(void)
{
	const uint64_t ceiling = MIB(1536), used = MIB(256);

	/* A result buffer too small for the whole structure is left alone. */
	struct {
		struct drm_amdgpu_memory_info mem;
		uint64_t spare;
	} big;
	memset(&big, 0, sizeof(big));
	big.mem.gtt.total_heap_size = GIB(32);
	CHECK(!info_query(AMDGPU_INFO_MEMORY, &big.mem, sizeof(big.mem) - 1, ceiling, used));
	CHECK(big.mem.gtt.total_heap_size == GIB(32));

	struct drm_amdgpu_info_vram_gtt vg = {.gtt_size = GIB(32)};
	CHECK(!info_query(AMDGPU_INFO_VRAM_GTT, &vg, sizeof(vg) - 1, ceiling, used));
	CHECK(vg.gtt_size == GIB(32));

	uint64_t usage[2] = {GIB(32), 0};
	CHECK(!info_query(AMDGPU_INFO_GTT_USAGE, usage, sizeof(usage[0]) - 1, ceiling, used));
	CHECK(usage[0] == GIB(32));

	/* A larger buffer than the structure is fine: the structure sits at its start. */
	CHECK(info_query(AMDGPU_INFO_GTT_USAGE, usage, sizeof(usage), ceiling, used));
	CHECK(usage[0] == ceiling);

	/* Other queries (VRAM usage, device info) are not touched. */
	for (uint32_t query = 0; query < 0x40; query++) {
		if (query == AMDGPU_INFO_MEMORY || query == AMDGPU_INFO_VRAM_GTT ||
		    query == AMDGPU_INFO_GTT_USAGE)
			continue;
		uint64_t words[16];
		for (size_t i = 0; i < 16; i++)
			words[i] = GIB(32) + i;
		uint64_t before[16];
		memcpy(before, words, sizeof(words));
		CHECK(!info_query(query, words, sizeof(words), ceiling, used));
		CHECK(memcmp(before, words, sizeof(words)) == 0);
	}

	/* A command that is not AMDGPU_INFO is never a target. */
	struct info_call c;
	struct drm_amdgpu_info req = {.return_pointer = (uintptr_t)&vg,
	                              .return_size = sizeof(vg),
	                              .query = AMDGPU_INFO_VRAM_GTT};
	encode_info(&c, &req);
	struct macrdnad_gaming_info_target target = {1, 2};
	CHECK(!macrdnad_gaming_find_info_target(DRM_IOCTL_AMDGPU_GEM_CREATE, c.frame, c.frame_len,
	                                        &target));
	CHECK(target.query == 0 && target.reply_offset == 0);
	CHECK(!macrdnad_gaming_find_info_target(DRM_IOCTL_AMDGPU_INFO, NULL, 0, &target));
	CHECK(!macrdnad_gaming_find_info_target(DRM_IOCTL_AMDGPU_INFO, c.frame, c.frame_len, NULL));
	printf("[PASS] amdgpu_info_ineligible_requests\n");
}

static void test_amdgpu_info_result_in_merged_segment(void)
{
	/* The result buffer overlaps the argument block, so libmlg_drm merges both into one
	 * IN|OUT segment and the result sits 16 bytes into it. */
	union {
		struct drm_amdgpu_info req;
		uint8_t raw[128];
	} blob;
	memset(&blob, 0, sizeof(blob));
	struct drm_amdgpu_memory_info mem;
	memset(&mem, 0, sizeof(mem));
	mem.gtt.total_heap_size = GIB(32);
	mem.gtt.usable_heap_size = GIB(32);
	mem.gtt.max_allocation = GIB(16);
	mem.gtt.heap_usage = MIB(8);
	memcpy(blob.raw + 16, &mem, sizeof(mem));
	blob.req.return_pointer = (uintptr_t)(blob.raw + 16);
	blob.req.return_size = sizeof(mem);
	blob.req.query = AMDGPU_INFO_MEMORY;

	struct info_call c;
	encode_info(&c, &blob.req);
	struct mlg_lx_frame head;
	memcpy(&head, c.frame, sizeof(head));
	CHECK(head.nsegs == 1);
	struct mlg_lx_segment seg;
	memcpy(&seg, c.frame + sizeof(head), sizeof(seg));
	CHECK(seg.dir == MLG_LX_SEG_INOUT && seg.size == 16 + sizeof(mem));

	struct macrdnad_gaming_info_target target;
	CHECK(macrdnad_gaming_find_info_target(DRM_IOCTL_AMDGPU_INFO, c.frame, c.frame_len,
	                                       &target));
	CHECK(target.query == AMDGPU_INFO_MEMORY);
	CHECK(target.reply_offset == sizeof(struct mlg_lx_reply) + 16);

	CHECK(info_roundtrip(&blob.req, MIB(1536), MIB(256)));
	memcpy(&mem, blob.raw + 16, sizeof(mem));
	CHECK(mem.gtt.total_heap_size == MIB(1536));
	CHECK(mem.gtt.usable_heap_size == MIB(1536));
	CHECK(mem.gtt.max_allocation == MIB(1536));
	CHECK(mem.gtt.heap_usage == MIB(256));
	printf("[PASS] amdgpu_info_result_in_merged_segment\n");
}

static void test_amdgpu_info_result_after_other_out_segments(void)
{
	/* By address: a 40-byte OUT range, the argument block (IN), the 96-byte result (OUT).
	 * The result is the second OUT segment, so the reply holds it after the first one's bytes. */
	enum { FIRST_OUT = 40, RESULT = 96 };
	const uint64_t va_first = 0x10000, va_arg = 0x20000, va_result = 0x30000;
	struct mlg_lx_segment segs[3] = {
		{.va = va_first, .size = FIRST_OUT, .dir = MLG_LX_SEG_OUT},
		{.va = va_arg, .size = sizeof(struct drm_amdgpu_info), .dir = MLG_LX_SEG_IN},
		{.va = va_result, .size = RESULT, .dir = MLG_LX_SEG_OUT},
	};
	uint8_t frame[sizeof(struct mlg_lx_frame) + sizeof(segs) + sizeof(struct drm_amdgpu_info)];
	memset(frame, 0, sizeof(frame));
	struct mlg_lx_frame head = {
		.magic = MLG_LX_FRAME_MAGIC,
		.version = MLG_LX_VERSION,
		.header_bytes = sizeof(head),
		.total_bytes = sizeof(frame),
		.cmd = DRM_IOCTL_AMDGPU_INFO,
		.arg = va_arg,
		.nsegs = 3,
	};
	segs[1].data_offset = sizeof(head) + sizeof(segs);
	memcpy(frame, &head, sizeof(head));
	memcpy(frame + sizeof(head), segs, sizeof(segs));
	struct drm_amdgpu_info req = {
		.return_pointer = va_result,
		.return_size = RESULT,
		.query = AMDGPU_INFO_MEMORY,
	};
	memcpy(frame + segs[1].data_offset, &req, sizeof(req));
	uint64_t out_bytes = 0;
	CHECK(mlg_lx_frame_check(frame, sizeof(frame), DRM_IOCTL_AMDGPU_INFO, &out_bytes) == 0);
	CHECK(out_bytes == FIRST_OUT + RESULT);

	struct macrdnad_gaming_info_target target;
	CHECK(macrdnad_gaming_find_info_target(DRM_IOCTL_AMDGPU_INFO, frame, sizeof(frame),
	                                       &target));
	CHECK(target.query == AMDGPU_INFO_MEMORY);
	CHECK(target.reply_offset == sizeof(struct mlg_lx_reply) + FIRST_OUT);

	uint8_t reply[sizeof(struct mlg_lx_reply) + FIRST_OUT + RESULT];
	memset(reply, 0xA5, sizeof(reply));
	struct drm_amdgpu_memory_info mem;
	memset(&mem, 0, sizeof(mem));
	mem.gtt.total_heap_size = GIB(32);
	mem.gtt.usable_heap_size = GIB(32);
	mem.gtt.heap_usage = MIB(1);
	memcpy(reply + target.reply_offset, &mem, sizeof(mem));
	CHECK(macrdnad_gaming_clamp_info_reply(&target, reply, sizeof(reply), MIB(1536), MIB(256)));
	memcpy(&mem, reply + target.reply_offset, sizeof(mem));
	CHECK(mem.gtt.total_heap_size == MIB(1536) && mem.gtt.usable_heap_size == MIB(1536));
	CHECK(mem.gtt.heap_usage == MIB(256));
	for (size_t i = 0; i < target.reply_offset;
	     i++) /* the first OUT segment is not ours to touch */
		CHECK(reply[i] == 0xA5);

	/* A result pointer in the IN segment, or in no segment, is not a target. */
	req.return_pointer = va_arg;
	memcpy(frame + segs[1].data_offset, &req, sizeof(req));
	CHECK(!macrdnad_gaming_find_info_target(DRM_IOCTL_AMDGPU_INFO, frame, sizeof(frame),
	                                        &target));
	req.return_pointer = 0x90000;
	memcpy(frame + segs[1].data_offset, &req, sizeof(req));
	CHECK(!macrdnad_gaming_find_info_target(DRM_IOCTL_AMDGPU_INFO, frame, sizeof(frame),
	                                        &target));
	/* A result that runs past its segment is not a target either. */
	req.return_pointer = va_result + 8;
	memcpy(frame + segs[1].data_offset, &req, sizeof(req));
	CHECK(!macrdnad_gaming_find_info_target(DRM_IOCTL_AMDGPU_INFO, frame, sizeof(frame),
	                                        &target));
	printf("[PASS] amdgpu_info_result_after_other_out_segments\n");
}

static void test_amdgpu_info_malformed_input_is_ignored(void)
{
	uint64_t usage = GIB(32);
	struct drm_amdgpu_info req = {
		.return_pointer = (uintptr_t)&usage,
		.return_size = sizeof(usage),
		.query = AMDGPU_INFO_GTT_USAGE,
	};
	struct info_call c;
	encode_info(&c, &req);
	build_reply(&c);

	/* Every truncation of the request is refused without reading past the end (ASan checks
	 * the exact-size heap copies). */
	for (size_t cut = 0; cut < c.frame_len; cut++) {
		uint8_t *copy = malloc(cut ? cut : 1);
		CHECK(copy != NULL);
		memcpy(copy, c.frame, cut);
		struct macrdnad_gaming_info_target t = {1, 2};
		CHECK(!macrdnad_gaming_find_info_target(DRM_IOCTL_AMDGPU_INFO, copy, cut, &t));
		CHECK(t.query == 0);
		free(copy);
	}

	/* A damaged header is refused: magic, version, total size, command, segment count. */
	for (int field = 0; field < 5; field++) {
		uint8_t bad[1024];
		memcpy(bad, c.frame, c.frame_len);
		struct mlg_lx_frame head;
		memcpy(&head, bad, sizeof(head));
		switch (field) {
		case 0:
			head.magic ^= 1u;
			break;
		case 1:
			head.version++;
			break;
		case 2:
			head.total_bytes++;
			break;
		case 3:
			head.cmd ^= 1u;
			break;
		default:
			head.nsegs = 0;
			break;
		}
		memcpy(bad, &head, sizeof(head));
		struct macrdnad_gaming_info_target t;
		CHECK(!macrdnad_gaming_find_info_target(DRM_IOCTL_AMDGPU_INFO, bad, c.frame_len,
		                                        &t));
	}

	/* A reply too short for the result is left unchanged. */
	struct macrdnad_gaming_info_target target;
	CHECK(macrdnad_gaming_find_info_target(DRM_IOCTL_AMDGPU_INFO, c.frame, c.frame_len,
	                                       &target));
	for (size_t len = 0; len < c.reply_len; len++) {
		uint8_t *copy = malloc(len ? len : 1);
		CHECK(copy != NULL);
		memcpy(copy, c.reply, len);
		CHECK(!macrdnad_gaming_clamp_info_reply(&target, copy, len, MIB(1536), MIB(256)));
		CHECK(memcmp(copy, c.reply, len) == 0);
		free(copy);
	}
	struct macrdnad_gaming_info_target none = {0, 0};
	CHECK(!macrdnad_gaming_clamp_info_reply(&none, c.reply, c.reply_len, MIB(1536), MIB(256)));
	CHECK(!macrdnad_gaming_clamp_info_reply(NULL, c.reply, c.reply_len, MIB(1536), MIB(256)));
	CHECK(!macrdnad_gaming_clamp_info_reply(&target, NULL, c.reply_len, MIB(1536), MIB(256)));
	printf("[PASS] amdgpu_info_malformed_input_is_ignored\n");
}

/* ------------------------------------------------------------------------- */
/* A mock driver behind libmlg_drm's transport seam                           */
/* ------------------------------------------------------------------------- */

#define MOCK_DEVS 16
#define MOCK_OBJS 256
#define MOCK_FENCES 256
#define MOCK_DEV_FD0 40
#define MOCK_SYNC_FD0 1000
#define LX_ETIME 62 /* Linux errno numbers the library maps to this platform's */
#define LX_EIO 5

struct mock_dev {
	bool open;
	uint32_t next_handle;
};
struct mock_obj {
	bool live;
	int dev;
	uint32_t handle;
	int fence;
};
struct mock_fence {
	bool created, fd_open, signaled;
};

static struct {
	pthread_mutex_t lock;
	pthread_cond_t changed; /* a fence signaled */
	struct mock_dev dev[MOCK_DEVS];
	struct mock_obj obj[MOCK_OBJS];
	struct mock_fence fence[MOCK_FENCES];
	int live_objs, open_devs;
	int waits_now, max_waits;       /* blocking waits inside the driver */
	int async_now, max_async;       /* calls libmlg_drm sent as sleeping (one slot each) */
	int max_wait_handles;           /* handles in the widest wait */
	int eintr_budget, eintr_sent;   /* next blocking waits fail with EINTR */
	int eagain_budget, eagain_sent; /* ... with EAGAIN (every async slot taken) */
	int eio_budget, eio_sent;       /* ... with EIO (the driver fails the call) */
	int opens_without_cloexec, unexpected_calls;
	int info_calls, last_info_async;
	uint32_t last_info_query;
	bool gone; /* every call fails with ENODEV, as when the daemon is down */
} mock = {
	.lock = PTHREAD_MUTEX_INITIALIZER,
	.changed = PTHREAD_COND_INITIALIZER,
};

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int mock_read(const int *field)
{
	pthread_mutex_lock(&mock.lock);
	int v = *field;
	pthread_mutex_unlock(&mock.lock);
	return v;
}

static void mock_set(int *field, int value)
{
	pthread_mutex_lock(&mock.lock);
	*field = value;
	pthread_mutex_unlock(&mock.lock);
}

static bool wait_eq(const int *field, int value, int timeout_ms)
{
	for (int i = 0; i < timeout_ms; i++) {
		if (mock_read(field) == value)
			return true;
		usleep(1000);
	}
	return mock_read(field) == value;
}

static bool wait_ge(const int *field, int value, int timeout_ms)
{
	for (int i = 0; i < timeout_ms; i++) {
		if (mock_read(field) >= value)
			return true;
		usleep(1000);
	}
	return mock_read(field) >= value;
}

/* Statistics are per test; call only while no watch is armed. */
static void mock_reset_stats(void)
{
	pthread_mutex_lock(&mock.lock);
	mock.max_waits = mock.max_async = mock.max_wait_handles = 0;
	mock.eintr_budget = mock.eintr_sent = 0;
	mock.eagain_budget = mock.eagain_sent = 0;
	mock.eio_budget = mock.eio_sent = 0;
	mock.info_calls = 0;
	mock.last_info_async = -1;
	mock.last_info_query = 0;
	mock.gone = false;
	pthread_mutex_unlock(&mock.lock);
}

/* A new driver sync_file descriptor, unsignaled. */
static int mock_new_fence(void)
{
	int fd = -1;
	pthread_mutex_lock(&mock.lock);
	for (int i = 0; i < MOCK_FENCES; i++) {
		if (!mock.fence[i].created) {
			mock.fence[i] = (struct mock_fence){.created = true, .fd_open = true};
			fd = MOCK_SYNC_FD0 + i;
			break;
		}
	}
	pthread_mutex_unlock(&mock.lock);
	CHECK(fd >= 0);
	return fd;
}

/* The fence signals; syncobjs that imported it see it even after its descriptor closed. */
static void mock_signal(int sync_fd)
{
	pthread_mutex_lock(&mock.lock);
	mock.fence[sync_fd - MOCK_SYNC_FD0].signaled = true;
	pthread_cond_broadcast(&mock.changed);
	pthread_mutex_unlock(&mock.lock);
}

static void mock_close_sync_fd(int sync_fd)
{
	pthread_mutex_lock(&mock.lock);
	mock.fence[sync_fd - MOCK_SYNC_FD0].fd_open = false;
	pthread_mutex_unlock(&mock.lock);
}

/* The driver goes away: every later call fails with ENODEV. */
static void mock_set_gone(bool gone)
{
	pthread_mutex_lock(&mock.lock);
	mock.gone = gone;
	pthread_mutex_unlock(&mock.lock);
}

/* The driver tore down every syncobj (its files closed with it), keeping descriptors valid. */
static void mock_drop_syncobjs(void)
{
	pthread_mutex_lock(&mock.lock);
	memset(mock.obj, 0, sizeof(mock.obj));
	mock.live_objs = 0;
	pthread_mutex_unlock(&mock.lock);
}

static int mock_dev_of(int fd)
{
	int i = fd - MOCK_DEV_FD0;
	return (i >= 0 && i < MOCK_DEVS && mock.dev[i].open) ? i : -1;
}

static struct mock_obj *mock_find(int dev, uint32_t handle)
{
	for (int i = 0; i < MOCK_OBJS; i++)
		if (mock.obj[i].live && mock.obj[i].dev == dev && mock.obj[i].handle == handle)
			return &mock.obj[i];
	return NULL;
}

static int mock_open(void *ctx, uint32_t dev, uint32_t flags)
{
	(void)ctx;
	int fd = -MLG_LX_ENOMEM;
	pthread_mutex_lock(&mock.lock);
	if (mock.gone) {
		pthread_mutex_unlock(&mock.lock);
		return -MLG_LX_ENODEV;
	}
	if (dev != MLG_LX_DEV_RENDER)
		mock.unexpected_calls++;
	if (!(flags & MLG_LX_O_CLOEXEC))
		mock.opens_without_cloexec++;
	for (int i = 0; i < MOCK_DEVS; i++) {
		if (!mock.dev[i].open) {
			mock.dev[i] = (struct mock_dev){.open = true, .next_handle = 1};
			mock.open_devs++;
			fd = MOCK_DEV_FD0 + i;
			break;
		}
	}
	pthread_mutex_unlock(&mock.lock);
	return fd;
}

static int mock_close(void *ctx, int fd)
{
	(void)ctx;
	pthread_mutex_lock(&mock.lock);
	int dev = mock_dev_of(fd);
	if (dev < 0) {
		pthread_mutex_unlock(&mock.lock);
		return -MLG_LX_EBADF;
	}
	for (int i = 0; i < MOCK_OBJS; i++) {
		if (mock.obj[i].live && mock.obj[i].dev == dev) {
			mock.obj[i].live = false;
			mock.live_objs--;
		}
	}
	mock.dev[dev].open = false;
	mock.open_devs--;
	pthread_mutex_unlock(&mock.lock);
	return 0;
}

/* Copy size IN bytes at client address va out of a request frame. */
static bool frame_in(const uint8_t *frame, uint64_t va, size_t size, void *dst)
{
	struct mlg_lx_frame head;
	memcpy(&head, frame, sizeof(head));
	for (uint32_t i = 0; i < head.nsegs; i++) {
		struct mlg_lx_segment seg;
		memcpy(&seg, frame + sizeof(head) + i * sizeof(seg), sizeof(seg));
		if (!(seg.dir & MLG_LX_SEG_IN) || va < seg.va || va - seg.va > seg.size ||
		    size > seg.size - (va - seg.va))
			continue;
		memcpy(dst, frame + seg.data_offset + (va - seg.va), size);
		return true;
	}
	return false;
}

/* The reply frame for a request: each OUT segment starts from its IN bytes (or zeros) with
 * the argument block replaced by new_arg, which is what a driver that edits only the
 * fields it owns leaves behind. */
static size_t mock_reply(const uint8_t *frame, uint8_t *rbuf, const void *new_arg, size_t arg_len,
                         int64_t result)
{
	struct mlg_lx_frame head;
	memcpy(&head, frame, sizeof(head));
	uint8_t *p = rbuf + sizeof(struct mlg_lx_reply);
	uint32_t outs = 0;
	for (uint32_t i = 0; i < head.nsegs; i++) {
		struct mlg_lx_segment seg;
		memcpy(&seg, frame + sizeof(head) + i * sizeof(seg), sizeof(seg));
		if (!(seg.dir & MLG_LX_SEG_OUT))
			continue;
		if (seg.dir & MLG_LX_SEG_IN)
			memcpy(p, frame + seg.data_offset, seg.size);
		else
			memset(p, 0, seg.size);
		if (head.arg >= seg.va && head.arg - seg.va <= seg.size &&
		    arg_len <= seg.size - (head.arg - seg.va))
			memcpy(p + (head.arg - seg.va), new_arg, arg_len);
		p += seg.size;
		outs++;
	}
	struct mlg_lx_reply rh = {
		.magic = MLG_LX_REPLY_MAGIC,
		.version = MLG_LX_VERSION,
		.header_bytes = sizeof(rh),
		.total_bytes = (uint32_t)(p - rbuf),
		.out_segments = outs,
		.result = result,
	};
	memcpy(rbuf, &rh, sizeof(rh));
	return (size_t)(p - rbuf);
}

/* DRM_IOCTL_SYNCOBJ_WAIT; mock.lock held. Returns a transport error, or 0 with *result set. */
static int mock_syncobj_wait(const struct mlg_lx_frame *head, const uint8_t *frame, int dev,
                             int async, struct drm_syncobj_wait *w, int64_t *result)
{
	uint32_t handles[MOCK_OBJS];
	int fence_of[MOCK_OBJS];
	if (w->count_handles == 0 || w->count_handles > MOCK_OBJS ||
	    !frame_in(frame, w->handles, w->count_handles * sizeof(uint32_t), handles)) {
		*result = -MLG_LX_EINVAL;
		return 0;
	}
	for (uint32_t i = 0; i < w->count_handles; i++) {
		struct mock_obj *o = mock_find(dev, handles[i]);
		if (!o) {
			*result = -MLG_LX_ENOENT;
			return 0;
		}
		if (o->fence < 0) {
			*result = -MLG_LX_EINVAL;
			return 0;
		}
		fence_of[i] = o->fence;
	}
	if ((int)w->count_handles > mock.max_wait_handles)
		mock.max_wait_handles = (int)w->count_handles;

	/* Time left, as the driver sees it: the library's conversion when the frame carries one. */
	uint64_t wait_ns = 0;
	if (head->flags & MLG_LX_FRAME_TIMEOUT)
		wait_ns = head->timeout_ns;
	else if (w->timeout_nsec > 0)
		wait_ns = 10ULL * 1000000000ULL;
	const bool blocking = wait_ns > 0;
	if (blocking) {
		if (mock.eintr_budget > 0) {
			mock.eintr_budget--;
			mock.eintr_sent++;
			*result = -MLG_LX_EINTR;
			return 0;
		}
		if (mock.eagain_budget > 0) {
			mock.eagain_budget--;
			mock.eagain_sent++;
			return -MLG_LX_EAGAIN;
		}
		if (mock.eio_budget > 0) {
			mock.eio_budget--;
			mock.eio_sent++;
			return -LX_EIO;
		}
		if (++mock.waits_now > mock.max_waits)
			mock.max_waits = mock.waits_now;
	}
	if (async && ++mock.async_now > mock.max_async)
		mock.max_async = mock.async_now;

	const bool all = (w->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) != 0;
	const uint64_t start = now_ns(), deadline = start + wait_ns;
	for (;;) {
		uint32_t signaled = 0;
		int first = -1;
		for (uint32_t i = 0; i < w->count_handles; i++) {
			if (!mock.fence[fence_of[i]].signaled)
				continue;
			signaled++;
			if (first < 0)
				first = (int)i;
		}
		if (all ? signaled == w->count_handles : first >= 0) {
			w->first_signaled = (uint32_t)(all ? 0 : first);
			*result = 0;
			break;
		}
		const uint64_t now = now_ns();
		if (!blocking || now >= deadline) {
			*result = -LX_ETIME;
			break;
		}
		const uint64_t nap = deadline - now;
		struct timespec ts = {.tv_sec = (time_t)(nap / 1000000000ULL),
		                      .tv_nsec = (long)(nap % 1000000000ULL)};
		pthread_cond_timedwait_relative_np(&mock.changed, &mock.lock, &ts);
	}
	if (async)
		mock.async_now--;
	if (blocking)
		mock.waits_now--;
	return 0;
}

static int mock_ioctl(void *ctx, int fd, uint32_t cmd, const void *vframe, size_t bytes, void *rbuf,
                      size_t cap, size_t *reply_bytes, int64_t *result, int async)
{
	(void)ctx;
	const uint8_t *frame = (const uint8_t *)vframe;
	uint64_t out = 0;
	CHECK(mlg_lx_frame_check(frame, bytes, cmd, &out) == 0);
	CHECK(cap >= mlg_lx_reply_bytes(out));
	struct mlg_lx_frame head;
	memcpy(&head, frame, sizeof(head));

	pthread_mutex_lock(&mock.lock);
	if (mock.gone) {
		pthread_mutex_unlock(&mock.lock);
		return -MLG_LX_ENODEV;
	}
	const int dev = mock_dev_of(fd);
	if (dev < 0) {
		pthread_mutex_unlock(&mock.lock);
		return -MLG_LX_EBADF;
	}
	int64_t res = 0;
	int terr = 0;
	uint8_t argbuf[64];
	size_t argsz = 0;
	switch (cmd) {
	case DRM_IOCTL_SYNCOBJ_CREATE: {
		struct drm_syncobj_create a;
		CHECK(frame_in(frame, head.arg, sizeof(a), &a));
		struct mock_obj *slot = NULL;
		for (int i = 0; i < MOCK_OBJS && !slot; i++)
			if (!mock.obj[i].live)
				slot = &mock.obj[i];
		if (!slot) {
			res = -MLG_LX_ENOMEM;
			break;
		}
		a.handle = mock.dev[dev].next_handle++;
		*slot = (struct mock_obj){
			.live = true, .dev = dev, .handle = a.handle, .fence = -1};
		mock.live_objs++;
		memcpy(argbuf, &a, sizeof(a));
		argsz = sizeof(a);
		break;
	}
	case DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE: {
		struct drm_syncobj_handle a;
		CHECK(frame_in(frame, head.arg, sizeof(a), &a));
		struct mock_obj *o = mock_find(dev, a.handle);
		int f = a.fd - MOCK_SYNC_FD0;
		if (!(a.flags & DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE) || !o) {
			res = -MLG_LX_EINVAL;
		} else if (f < 0 || f >= MOCK_FENCES || !mock.fence[f].created ||
		           !mock.fence[f].fd_open) {
			res = -MLG_LX_EINVAL; /* what Linux answers for a descriptor that is no sync_file */
		} else {
			o->fence = f;
		}
		memcpy(argbuf, &a, sizeof(a));
		argsz = sizeof(a);
		break;
	}
	case DRM_IOCTL_SYNCOBJ_DESTROY: {
		struct drm_syncobj_destroy a;
		CHECK(frame_in(frame, head.arg, sizeof(a), &a));
		struct mock_obj *o = mock_find(dev, a.handle);
		if (!o) {
			res = -MLG_LX_EINVAL;
		} else {
			o->live = false;
			mock.live_objs--;
		}
		memcpy(argbuf, &a, sizeof(a));
		argsz = sizeof(a);
		break;
	}
	case DRM_IOCTL_SYNCOBJ_WAIT: {
		struct drm_syncobj_wait a;
		CHECK(frame_in(frame, head.arg, sizeof(a), &a));
		terr = mock_syncobj_wait(&head, frame, dev, async, &a, &res);
		memcpy(argbuf, &a, sizeof(a));
		argsz = sizeof(a);
		break;
	}
	case DRM_IOCTL_AMDGPU_INFO: {
		struct drm_amdgpu_info a;
		CHECK(frame_in(frame, head.arg, sizeof(a), &a));
		mock.info_calls++;
		mock.last_info_async = async;
		mock.last_info_query = a.query;
		break;
	}
	default:
		mock.unexpected_calls++;
		res = -MLG_LX_ENOTTY;
		break;
	}
	pthread_mutex_unlock(&mock.lock);
	if (terr != 0)
		return terr;

	*reply_bytes = mock_reply(frame, (uint8_t *)rbuf, argbuf, argsz, res);
	*result = res;
	return 0;
}

static const struct mlg_transport mock_transport = {
	.open = mock_open,
	.close = mock_close,
	.ioctl = mock_ioctl,
};

/* ------------------------------------------------------------------------- */
/* macrdna_mlg_sync_file_watch()                                              */
/* ------------------------------------------------------------------------- */

#define LONG_TIMEOUT_NS (30ULL * 1000000000ULL)

static void make_pipe(int *rd, int *wr)
{
	int p[2];
	CHECK(pipe(p) == 0);
	*rd = p[0];
	*wr = p[1];
}

/* Wait up to timeout_ms on the reader's end: 1 and *byte when a byte arrived, 0 at EOF
 * (the library closed its end without one), -1 when neither happened. */
static int read_wake(int rd, int timeout_ms, uint8_t *byte)
{
	struct pollfd p = {.fd = rd, .events = POLLIN};
	int r = poll(&p, 1, timeout_ms);
	if (r == 0)
		return -1;
	CHECK(r > 0);
	ssize_t n = read(rd, byte, 1);
	CHECK(n >= 0);
	return (int)n;
}

static void sync_watch_test_begin(void)
{
	CHECK(wait_eq(&mock.live_objs, 0, 3000)); /* the previous test's watches have ended */
	mock_reset_stats();
}

static void test_sync_watch_wakes_on_signal(void)
{
	sync_watch_test_begin();
	int rd, wr;
	make_pipe(&rd, &wr);
	int fence = mock_new_fence();
	CHECK(macrdna_mlg_sync_file_watch(fence, wr, LONG_TIMEOUT_NS) == 0);
	mock_close_sync_fd(fence); /* the watch no longer needs the descriptor... */
	CHECK(mock_read(&mock.live_objs) ==
	      1); /* ...because the fence is imported before the call returns */

	uint8_t b = 0;
	CHECK(read_wake(rd, 100, &b) == -1); /* nothing while the fence is pending */
	mock_signal(fence);
	CHECK(read_wake(rd, 5000, &b) == 1 && b == 1);
	CHECK(read_wake(rd, 5000, &b) == 0);      /* then EOF: the library closed its end */
	CHECK(wait_eq(&mock.live_objs, 0, 3000)); /* and destroyed the syncobj */
	CHECK(mock_read(&mock.opens_without_cloexec) == 0);
	CHECK(mock_read(&mock.unexpected_calls) == 0);
	close(rd);
	printf("[PASS] sync_watch_wakes_on_signal\n");
}

static void test_sync_watch_already_signaled(void)
{
	sync_watch_test_begin();
	int rd, wr;
	make_pipe(&rd, &wr);
	int fence = mock_new_fence();
	mock_signal(fence);
	/* Even with a zero timeout (a single check), a fence that has signaled wakes the reader. */
	CHECK(macrdna_mlg_sync_file_watch(fence, wr, 0) == 0);
	uint8_t b = 0;
	CHECK(read_wake(rd, 5000, &b) == 1 && b == 1);
	CHECK(wait_eq(&mock.live_objs, 0, 3000));
	close(rd);

	/* A zero timeout on a pending fence ends with EOF and no byte. */
	make_pipe(&rd, &wr);
	fence = mock_new_fence();
	CHECK(macrdna_mlg_sync_file_watch(fence, wr, 0) == 0);
	CHECK(read_wake(rd, 5000, &b) == 0);
	CHECK(wait_eq(&mock.live_objs, 0, 3000));
	close(rd);
	printf("[PASS] sync_watch_already_signaled\n");
}

static void test_sync_watch_timeout_is_eof(void)
{
	sync_watch_test_begin();
	int rd, wr;
	make_pipe(&rd, &wr);
	int fence = mock_new_fence();
	const uint64_t t0 = now_ns();
	CHECK(macrdna_mlg_sync_file_watch(fence, wr, 80ULL * 1000000ULL) == 0);
	uint8_t b = 0xFF;
	CHECK(read_wake(rd, 5000, &b) == 0);        /* EOF, never a byte */
	CHECK(now_ns() - t0 >= 70ULL * 1000000ULL); /* the deadline was honored, not cut short */
	CHECK(wait_eq(&mock.live_objs, 0, 3000));   /* the syncobj is destroyed on expiry too */
	close(rd);
	printf("[PASS] sync_watch_timeout_is_eof\n");
}

static void test_sync_watch_rejects_bad_arguments(void)
{
	sync_watch_test_begin();
	int rd, wr;
	make_pipe(&rd, &wr);
	int fence = mock_new_fence();

	CHECK(macrdna_mlg_sync_file_watch(-1, wr, LONG_TIMEOUT_NS) == -1 && errno == EINVAL);
	CHECK(macrdna_mlg_sync_file_watch(fence, -1, LONG_TIMEOUT_NS) == -1 && errno == EINVAL);

	/* A descriptor that is not a driver sync_file fails here, not later, and leaves nothing behind. */
	errno = 0;
	CHECK(macrdna_mlg_sync_file_watch(MOCK_SYNC_FD0 + MOCK_FENCES - 1, wr, LONG_TIMEOUT_NS) ==
	      -1);
	CHECK(errno == EINVAL);
	CHECK(mock_read(&mock.live_objs) == 0);
	mock_close_sync_fd(fence);
	errno = 0;
	CHECK(macrdna_mlg_sync_file_watch(fence, wr, LONG_TIMEOUT_NS) == -1 && errno == EINVAL);
	CHECK(mock_read(&mock.live_objs) == 0);

	/* The caller kept wake_write_fd: it is still open and its own to use. */
	uint8_t b = 7;
	CHECK(write(wr, &b, 1) == 1);
	b = 0;
	CHECK(read_wake(rd, 1000, &b) == 1 && b == 7);
	close(wr);

	/* A closed wake descriptor is refused before anything is imported. */
	int fence2 = mock_new_fence();
	errno = 0;
	CHECK(macrdna_mlg_sync_file_watch(fence2, wr, LONG_TIMEOUT_NS) == -1 && errno == EBADF);
	CHECK(mock_read(&mock.live_objs) == 0);
	close(rd);
	printf("[PASS] sync_watch_rejects_bad_arguments\n");
}

static void test_sync_watch_wake_fd_cannot_raise_sigpipe(void)
{
	sync_watch_test_begin();
	int rd, wr;
	make_pipe(&rd, &wr);
	int fence = mock_new_fence();
	CHECK(macrdna_mlg_sync_file_watch(fence, wr, LONG_TIMEOUT_NS) == 0);
	CHECK(fcntl(wr, F_GETNOSIGPIPE) ==
	      1); /* armed with SIGPIPE off, still ours to inspect until it ends */
	close(rd);
	mock_signal(fence); /* the wake races the reader's departure: neither order may signal */
	CHECK(wait_eq(&mock.live_objs, 0, 3000));
	printf("[PASS] sync_watch_wake_fd_cannot_raise_sigpipe\n");
}

static void test_sync_watch_early_reader_close_is_reaped(void)
{
	sync_watch_test_begin();
	int rd, wr;
	make_pipe(&rd, &wr);
	int fence = mock_new_fence();
	CHECK(macrdna_mlg_sync_file_watch(fence, wr, LONG_TIMEOUT_NS) == 0);
	CHECK(mock_read(&mock.live_objs) == 1);
	close(rd); /* the reader leaves long before the fence or the 30 s timeout */

	CHECK(wait_eq(&mock.live_objs, 0,
	              3000)); /* the watch ended without waiting the fence out */
	errno = 0;
	CHECK(fcntl(wr, F_GETFD) == -1 && errno == EBADF); /* and closed its end */
	printf("[PASS] sync_watch_early_reader_close_is_reaped\n");
}

static void test_sync_watch_eintr_is_retried(void)
{
	sync_watch_test_begin();
	int rd, wr;
	make_pipe(&rd, &wr);
	int fence = mock_new_fence();
	mock_set(&mock.eintr_budget, 3);
	CHECK(macrdna_mlg_sync_file_watch(fence, wr, LONG_TIMEOUT_NS) == 0);
	mock_signal(fence);
	uint8_t b = 0;
	CHECK(read_wake(rd, 5000, &b) == 1 && b == 1);
	CHECK(mock_read(&mock.eintr_sent) == 3);
	CHECK(wait_eq(&mock.live_objs, 0, 3000));
	close(rd);
	printf("[PASS] sync_watch_eintr_is_retried\n");
}

static void test_sync_watch_eagain_falls_back_to_polling(void)
{
	sync_watch_test_begin();
	int rd, wr, rd2, wr2;
	make_pipe(&rd, &wr);
	make_pipe(&rd2, &wr2);
	int signaled = mock_new_fence(), pending = mock_new_fence();
	/* Every async slot is taken: the blocking waits fail with EAGAIN. The watcher still
	 * answers for each fence with non-blocking looks, which take no slot. */
	mock_set(&mock.eagain_budget, 6);
	mock_signal(signaled);
	CHECK(macrdna_mlg_sync_file_watch(signaled, wr, LONG_TIMEOUT_NS) == 0);
	CHECK(macrdna_mlg_sync_file_watch(pending, wr2, LONG_TIMEOUT_NS) == 0);
	uint8_t b = 0;
	CHECK(read_wake(rd, 5000, &b) == 1 && b == 1);
	CHECK(read_wake(rd2, 100, &b) == -1);
	mock_signal(pending);
	CHECK(read_wake(rd2, 5000, &b) == 1 && b == 1);
	CHECK(mock_read(&mock.eagain_sent) >= 1);
	CHECK(wait_eq(&mock.live_objs, 0, 3000));
	close(rd);
	close(rd2);
	printf("[PASS] sync_watch_eagain_falls_back_to_polling\n");
}

static void test_sync_watch_survives_driver_errors(void)
{
	sync_watch_test_begin();
	int rd, wr;
	make_pipe(&rd, &wr);
	int fence = mock_new_fence();
	uint8_t b = 0;

	/* The driver fails a few waits for a reason no syncobj explains: the watcher pauses,
	 * asks again, and the watch still completes. */
	mock_set(&mock.eio_budget, 3);
	CHECK(macrdna_mlg_sync_file_watch(fence, wr, LONG_TIMEOUT_NS) == 0);
	CHECK(wait_eq(&mock.eio_sent, 3, 3000));
	CHECK(read_wake(rd, 100, &b) == -1);
	mock_signal(fence);
	CHECK(read_wake(rd, 5000, &b) == 1 && b == 1);
	CHECK(wait_eq(&mock.live_objs, 0, 3000));
	close(rd);

	/* A driver that keeps failing does not spin the watcher, and a deadline still ends the
	 * watch: the pause between attempts bounds them to a few dozen in 100 ms. */
	make_pipe(&rd, &wr);
	fence = mock_new_fence();
	mock_set(&mock.eio_budget, 1000000);
	mock_set(&mock.eio_sent, 0);
	const uint64_t t0 = now_ns();
	CHECK(macrdna_mlg_sync_file_watch(fence, wr, 100ULL * 1000000ULL) == 0);
	CHECK(read_wake(rd, 5000, &b) == 0);
	CHECK(now_ns() - t0 >= 90ULL * 1000000ULL);
	CHECK(mock_read(&mock.eio_sent) < 100);
	CHECK(wait_eq(&mock.live_objs, 0, 3000));
	close(rd);
	printf("[PASS] sync_watch_survives_driver_errors\n");
}

static void test_sync_watch_driver_gone_ends_watches(void)
{
	sync_watch_test_begin();
	int rd, wr;
	make_pipe(&rd, &wr);
	int fence = mock_new_fence();
	CHECK(macrdna_mlg_sync_file_watch(fence, wr, LONG_TIMEOUT_NS) == 0);

	/* The driver goes away with the watch armed: it ends without a byte. */
	mock_set_gone(true);
	uint8_t b = 0;
	CHECK(read_wake(rd, 5000, &b) == 0);
	close(rd);

	/* While it is gone nothing new arms, and the caller keeps its descriptors. */
	make_pipe(&rd, &wr);
	int fence2 = mock_new_fence();
	errno = 0;
	CHECK(macrdna_mlg_sync_file_watch(fence2, wr, LONG_TIMEOUT_NS) == -1 && errno == ENODEV);
	b = 9;
	CHECK(write(wr, &b, 1) == 1);
	b = 0;
	CHECK(read_wake(rd, 1000, &b) == 1 && b == 9);
	close(wr);
	close(rd);

	/* A driver that is back (its syncobjs are gone for good) arms watches again. */
	mock_set_gone(false);
	mock_drop_syncobjs();
	make_pipe(&rd, &wr);
	fence = mock_new_fence();
	CHECK(macrdna_mlg_sync_file_watch(fence, wr, LONG_TIMEOUT_NS) == 0);
	mock_signal(fence);
	CHECK(read_wake(rd, 5000, &b) == 1 && b == 1);
	CHECK(wait_eq(&mock.live_objs, 0, 3000));
	close(rd);
	printf("[PASS] sync_watch_driver_gone_ends_watches\n");
}

static void test_sync_watch_many_watches_share_one_wait(void)
{
	enum { WATCHES = MLG_LX_MAX_ASYNC + 8 }; /* more than MLG_LX_MAX_ASYNC */
	_Static_assert(WATCHES > MLG_LX_MAX_ASYNC, "more watches than the driver's async slots");
	sync_watch_test_begin();
	int rd[WATCHES], wr[WATCHES], fence[WATCHES];
	for (int i = 0; i < WATCHES; i++) {
		make_pipe(&rd[i], &wr[i]);
		fence[i] = mock_new_fence();
		CHECK(macrdna_mlg_sync_file_watch(fence[i], wr[i], LONG_TIMEOUT_NS) == 0);
	}
	CHECK(mock_read(&mock.live_objs) == WATCHES);
	/* One wait covers every watch (it widens within one slice of the last arrival). */
	CHECK(wait_ge(&mock.max_wait_handles, WATCHES, 3000));

	uint8_t b = 0;
	for (int i = 0; i < WATCHES; i++)
		CHECK(read_wake(rd[i], 0, &b) == -1);

	/* The wait returns when any one fence signals: that watch's reader wakes while the rest
	 * stay quiet. */
	const int first = WATCHES / 2;
	mock_signal(fence[first]);
	CHECK(read_wake(rd[first], 5000, &b) == 1 && b == 1);
	for (int i = 0; i < WATCHES; i++)
		if (i != first)
			CHECK(read_wake(rd[i], 0, &b) == -1);

	for (int i = WATCHES - 1; i >= 0; i--)
		if (i != first)
			mock_signal(fence[i]);
	for (int i = 0; i < WATCHES; i++) {
		if (i != first)
			CHECK(read_wake(rd[i], 5000, &b) == 1 && b == 1);
		CHECK(read_wake(rd[i], 5000, &b) == 0);
		close(rd[i]);
	}
	CHECK(wait_eq(&mock.live_objs, 0, 3000));
	/* Never more than one blocking driver call, so one async slot, for all of them. */
	CHECK(mock_read(&mock.max_waits) == 1);
	CHECK(mock_read(&mock.max_async) == 1);
	printf("[PASS] sync_watch_many_watches_share_one_wait\n");
}

static void test_sync_file_info_emulation(void)
{
	sync_watch_test_begin();
	const int devs = mock_read(&mock.open_devs);
	int fence = mock_new_fence();
	struct sync_file_info info;
	memset(&info, 0, sizeof(info));
	CHECK(macrdna_mlg_ioctl(fence, SYNC_IOC_FILE_INFO, &info) == 0);
	CHECK(info.status == 0 && info.num_fences == 1);
	mock_signal(fence);
	memset(&info, 0, sizeof(info));
	CHECK(macrdna_mlg_ioctl(fence, SYNC_IOC_FILE_INFO, &info) == 0);
	CHECK(info.status == 1 && info.num_fences == 1);
	CHECK(wait_eq(&mock.live_objs, 0,
	              3000)); /* the probe cleans up its syncobj and descriptor */
	errno = 0;
	CHECK(macrdna_mlg_ioctl(MOCK_SYNC_FD0 + MOCK_FENCES - 1, SYNC_IOC_FILE_INFO, &info) == -1);
	CHECK(errno == EINVAL);
	CHECK(mock_read(&mock.live_objs) == 0);
	CHECK(mock_read(&mock.open_devs) == devs); /* every probe closed the device it opened */
	printf("[PASS] sync_file_info_emulation\n");
}

static void encode_amdgpu_info_frame(uint32_t query, void *out_buf, size_t out_sz,
                                     uint8_t *frame_buf, size_t frame_cap, size_t *frame_len)
{
	struct drm_amdgpu_info req;
	memset(&req, 0, sizeof(req));
	req.return_pointer = (uint64_t)(uintptr_t)out_buf;
	req.return_size = (uint32_t)out_sz;
	req.query = query;

	struct mlg_lx_span spans[8];
	uint32_t nspans = 0;
	uint64_t timeout_va = 0;
	CHECK(mlg_lx_describe(MLG_LX_DEV_RENDER, DRM_IOCTL_AMDGPU_INFO, (uint64_t)(uintptr_t)&req,
	                      spans, 8, &nspans, &timeout_va) == 0);
	uint64_t out_bytes = 0;
	long len = mlg_lx_encode(DRM_IOCTL_AMDGPU_INFO, (uint64_t)(uintptr_t)&req, spans, nspans,
	                         timeout_va, 0, frame_buf, frame_cap, &out_bytes);
	CHECK(len > 0);
	*frame_len = (size_t)len;
}

static void test_amdgpu_info_sleeps_classification(void)
{
	static const uint32_t nosleep_queries[] = {
		AMDGPU_INFO_ACCEL_WORKING,
		AMDGPU_INFO_TIMESTAMP,
		AMDGPU_INFO_NUM_BYTES_MOVED,
		AMDGPU_INFO_VRAM_USAGE,
		AMDGPU_INFO_GTT_USAGE,
		AMDGPU_INFO_GDS_CONFIG,
		AMDGPU_INFO_VRAM_GTT,
		AMDGPU_INFO_VIS_VRAM_USAGE,
		AMDGPU_INFO_NUM_EVICTIONS,
		AMDGPU_INFO_MEMORY,
		AMDGPU_INFO_NUM_VRAM_CPU_PAGE_FAULTS,
		AMDGPU_INFO_VRAM_LOST_COUNTER,
		AMDGPU_INFO_MAX_IBS,
		AMDGPU_INFO_GPUVM_FAULT,
	};
	static const uint32_t sleep_queries[] = {
		AMDGPU_INFO_DEV_INFO,   AMDGPU_INFO_SENSOR,      AMDGPU_INFO_READ_MMR_REG,
		AMDGPU_INFO_FW_VERSION, AMDGPU_INFO_VBIOS,       AMDGPU_INFO_HW_IP_INFO,
		AMDGPU_INFO_VIDEO_CAPS, AMDGPU_INFO_UQ_FW_AREAS, 0xdeadbeefu,
	};
	uint8_t out_buf[256];
	uint8_t frame[512];
	size_t flen = 0;

	for (size_t i = 0; i < sizeof(nosleep_queries) / sizeof(nosleep_queries[0]); i++) {
		encode_amdgpu_info_frame(nosleep_queries[i], out_buf, sizeof(out_buf), frame,
		                         sizeof(frame), &flen);
		CHECK(mlg_lx_cmd_sleeps(MLG_LX_DEV_RENDER, DRM_IOCTL_AMDGPU_INFO, frame, flen) ==
		      0);
	}
	for (size_t i = 0; i < sizeof(sleep_queries) / sizeof(sleep_queries[0]); i++) {
		encode_amdgpu_info_frame(sleep_queries[i], out_buf, sizeof(out_buf), frame,
		                         sizeof(frame), &flen);
		CHECK(mlg_lx_cmd_sleeps(MLG_LX_DEV_RENDER, DRM_IOCTL_AMDGPU_INFO, frame, flen) ==
		      1);
	}

	/* Fail-closed checks: non-render devices, truncated frames, NULL frame, arg overflow */
	encode_amdgpu_info_frame(AMDGPU_INFO_MEMORY, out_buf, sizeof(out_buf), frame, sizeof(frame),
	                         &flen);
	CHECK(mlg_lx_cmd_sleeps(MLG_LX_DEV_PRIMARY, DRM_IOCTL_AMDGPU_INFO, frame, flen) == 1);
	CHECK(mlg_lx_cmd_sleeps(MLG_LX_DEV_KFD, DRM_IOCTL_AMDGPU_INFO, frame, flen) == 1);
	CHECK(mlg_lx_cmd_sleeps(MLG_LX_DEV_RENDER, DRM_IOCTL_AMDGPU_INFO, NULL, flen) == 1);
	CHECK(mlg_lx_cmd_sleeps(MLG_LX_DEV_RENDER, DRM_IOCTL_AMDGPU_INFO, frame,
	                        sizeof(struct mlg_lx_frame) - 1) == 1);

	struct mlg_lx_frame bad_head;
	memcpy(&bad_head, frame, sizeof(bad_head));
	bad_head.arg = UINT64_MAX - 4ULL;
	memcpy(frame, &bad_head, sizeof(bad_head));
	CHECK(mlg_lx_cmd_sleeps(MLG_LX_DEV_RENDER, DRM_IOCTL_AMDGPU_INFO, frame, flen) == 1);

	printf("[PASS] amdgpu_info_sleeps_classification\n");
}

static void test_amdgpu_info_client_routing_nosleep_vs_async(void)
{
	sync_watch_test_begin();
	int fd = mlg_open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	CHECK(fd >= 0);

	static const uint32_t nosleep_queries[] = {
		AMDGPU_INFO_MEMORY,         AMDGPU_INFO_VRAM_GTT,  AMDGPU_INFO_VRAM_USAGE,
		AMDGPU_INFO_VIS_VRAM_USAGE, AMDGPU_INFO_GTT_USAGE, AMDGPU_INFO_TIMESTAMP,
		AMDGPU_INFO_GPUVM_FAULT,
	};
	static const uint32_t sleep_queries[] = {
		AMDGPU_INFO_SENSOR,
		AMDGPU_INFO_DEV_INFO,
		AMDGPU_INFO_READ_MMR_REG,
	};
	uint8_t out_buf[256];

	for (size_t i = 0; i < sizeof(nosleep_queries) / sizeof(nosleep_queries[0]); i++) {
		struct drm_amdgpu_info req;
		memset(&req, 0, sizeof(req));
		req.return_pointer = (uint64_t)(uintptr_t)out_buf;
		req.return_size = sizeof(out_buf);
		req.query = nosleep_queries[i];
		CHECK(mlg_ioctl(fd, DRM_IOCTL_AMDGPU_INFO, &req) == 0);
		CHECK(mock_read(&mock.last_info_async) == 0);
	}
	for (size_t i = 0; i < sizeof(sleep_queries) / sizeof(sleep_queries[0]); i++) {
		struct drm_amdgpu_info req;
		memset(&req, 0, sizeof(req));
		req.return_pointer = (uint64_t)(uintptr_t)out_buf;
		req.return_size = sizeof(out_buf);
		req.query = sleep_queries[i];
		CHECK(mlg_ioctl(fd, DRM_IOCTL_AMDGPU_INFO, &req) == 0);
		CHECK(mock_read(&mock.last_info_async) != 0);
	}

	CHECK(mlg_close(fd) == 0);
	printf("[PASS] amdgpu_info_client_routing_nosleep_vs_async\n");
}

typedef void (*test_fn)(void);

int main(void)
{
	/* The mock transport goes in before libmlg_drm sees its first call. */
	CHECK(mlg_drm_set_transport(&mock_transport) == 0);

	static const test_fn tests[] = {
		test_24_slab_growth_and_gaming_constants,
		test_slab_pool_geometry,
		test_amdgpu_info_memory_clamping,
		test_amdgpu_info_memory_zero_fields,
		test_amdgpu_info_vram_gtt_clamping,
		test_amdgpu_info_gtt_usage_clamping,
		test_amdgpu_info_ineligible_requests,
		test_amdgpu_info_result_in_merged_segment,
		test_amdgpu_info_result_after_other_out_segments,
		test_amdgpu_info_malformed_input_is_ignored,
		test_sync_watch_wakes_on_signal,
		test_sync_watch_already_signaled,
		test_sync_watch_timeout_is_eof,
		test_sync_watch_rejects_bad_arguments,
		test_sync_watch_wake_fd_cannot_raise_sigpipe,
		test_sync_watch_early_reader_close_is_reaped,
		test_sync_watch_eintr_is_retried,
		test_sync_watch_eagain_falls_back_to_polling,
		test_sync_watch_survives_driver_errors,
		test_sync_watch_driver_gone_ends_watches,
		test_sync_watch_many_watches_share_one_wait,
		test_sync_file_info_emulation,
		test_amdgpu_info_sleeps_classification,
		test_amdgpu_info_client_routing_nosleep_vs_async,
	};
	const size_t count = sizeof(tests) / sizeof(tests[0]);
	for (size_t i = 0; i < count; i++)
		tests[i]();
	printf("ALL MACRDNA GAMING DRM SUITES PASSED (%zu/%zu)\n", count, count);
	return 0;
}
