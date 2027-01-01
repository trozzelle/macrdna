/*
 * Offline ASan/UBSan test suite for the macrdna display agent:
 *
 *  1. display client wrapper round trip (ctrl / alloc+map / present / free)
 *     against the daemon's real display handlers served over a socketpair;
 *  2. live Apple Silicon Metal dirty-rect blit from an IOSurface into a
 *     slab-backed staging surface wrapped zero-copy
 *     (MACRDNA_METAL_FLAG_ZERO_COPY_ONLY): bit-exact inside the dirty rects,
 *     untouched outside, with the daemon-side slab view identical, followed
 *     by reverse-order teardown (texture -> buffer -> surface free);
 *  3. dirty-rect clipping against a pixel-by-pixel model, and coalescing of
 *     more rects than the wire carries;
 *  4. staging-ring damage accumulation: every slot, however many frames it
 *     missed, ends up an exact copy of the newest frame after one blit;
 *  5. staging-ring in-flight tracking against a model of the daemon's
 *     mailbox and flip queue: a slot the daemon can still read is never
 *     handed out;
 *  6. refresh-rate resolution for the mirrored mode;
 *  7. display client rejection of a surface reply whose stride cannot hold a
 *     row once the width is multiplied out in 64 bits.
 */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>

#include "macrdna_display_blit.h"
#include "macrdna_display_client.h"
#include "macrdna_metal.h"
#include "macrdna_slab_pool.h"
#include "macrdna_wire.h"
#include "macrdnad_display.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <vector>
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(cond)                                                                                \
	do {                                                                                       \
		if (!(cond)) {                                                                     \
			std::fprintf(stderr, "CHECK failed %s:%d: %s\n", __FILE__, __LINE__,       \
			             #cond);                                                       \
			std::abort();                                                              \
		}                                                                                  \
	} while (0)

/* ------------------------------------------------------------------------- */
/* Daemon-side harness: real display handlers over a slab pool                */
/* ------------------------------------------------------------------------- */

struct Env {
	struct macrdna_slab_pool *pool;
	uint64_t next_iova;
	uint32_t active_surfaces;
	uint32_t present_calls;
	uint32_t last_rect_count;
	uint32_t last_move_count;
	uint64_t last_capture_ns;
	struct macrdna_display_rect_wire last_rects[MACRDNA_DISPLAY_MAX_RECTS];
	void *last_cpu; /* daemon-side view of the last surface */
};

struct HwSurface {
	Env *env;
	void *cpu_addr;
	void (*backing_released)(void *release_ctx);
	void *release_ctx;
};

static int alloc_slab(void *ctx, size_t requested_bytes, struct macrdna_slab_backing *out)
{
	Env *env = static_cast<Env *>(ctx);
	char name[64];
	static unsigned seq = 0;
	std::snprintf(name, sizeof(name), "/macrdna_dagent_%d_%u", static_cast<int>(getpid()),
	              ++seq);
	int fd = shm_open(name, O_CREAT | O_RDWR | O_EXCL, 0600);
	if (fd < 0)
		return -1;
	shm_unlink(name);
	if (ftruncate(fd, static_cast<off_t>(requested_bytes)) != 0) {
		close(fd);
		return -1;
	}
	void *p = mmap(nullptr, requested_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED) {
		close(fd);
		return -1;
	}
	std::memset(out, 0, sizeof(*out));
	out->cpu_base = static_cast<uint8_t *>(p);
	out->size = requested_bytes;
	out->shm_fd = fd;
	out->nsegments = 1;
	out->segments[0].iova = env->next_iova;
	out->segments[0].len = requested_bytes;
	env->next_iova += requested_bytes;
	return 0;
}

static int env_va_to_slab(void *ctx, const void *va, uint32_t *slab_id, uint64_t *slab_off,
                          uint64_t *slab_rem)
{
	return macrdna_slab_pool_va_to_slab(static_cast<Env *>(ctx)->pool, va, slab_id, slab_off,
	                                    slab_rem);
}

static int env_slab_fd(void *ctx, uint32_t slab_id, size_t *slab_size)
{
	return macrdna_slab_pool_slab_fd(static_cast<Env *>(ctx)->pool, slab_id, slab_size);
}

static int hw_status(void *, struct macrdna_display_report_wire *out)
{
	std::memset(out, 0, sizeof(*out));
	out->connectors = 1;
	out->hotplug_epoch = 7;
	std::snprintf(out->connector[0].name, sizeof(out->connector[0].name), "DP-1");
	out->connector[0].status = 1;
	return 0;
}

static int hw_surface_alloc(void *hw_ctx, uint32_t, uint32_t, uint32_t, uint64_t aligned_size,
                            void (*backing_released)(void *release_ctx), void *release_ctx,
                            void **cpu_out, void **hw_surface_out)
{
	Env *env = static_cast<Env *>(hw_ctx);
	void *cpu = nullptr;
	uint64_t iova = 0;
	if (macrdna_slab_pool_alloc(env->pool, static_cast<size_t>(aligned_size), &cpu, &iova) != 0)
		return -MACRDNA_LX_ENOMEM;
	HwSurface *hs = static_cast<HwSurface *>(std::calloc(1, sizeof(*hs)));
	CHECK(hs != nullptr);
	hs->env = env;
	hs->cpu_addr = cpu;
	hs->backing_released = backing_released;
	hs->release_ctx = release_ctx;
	env->active_surfaces++;
	env->last_cpu = cpu;
	*cpu_out = cpu;
	*hw_surface_out = hs;
	return 0;
}

static void hw_surface_release(void *, void *hw_surface)
{
	HwSurface *hs = static_cast<HwSurface *>(hw_surface);
	if (!hs)
		return;
	CHECK(macrdna_slab_pool_free(hs->env->pool, hs->cpu_addr) == 0);
	if (hs->backing_released)
		hs->backing_released(hs->release_ctx);
	hs->env->active_surfaces--;
	std::free(hs);
}

static int hw_surface_present(void *hw_ctx, void *, const struct macrdna_display_rect_wire *rects,
                              uint32_t rect_count, const struct macrdna_display_move_wire *,
                              uint32_t move_count, uint64_t capture_ns,
                              struct macrdna_display_stats_wire *stats_out)
{
	Env *env = static_cast<Env *>(hw_ctx);
	env->present_calls++;
	env->last_rect_count = rect_count;
	env->last_move_count = move_count;
	env->last_capture_ns = capture_ns;
	if (rect_count > 0)
		std::memcpy(env->last_rects, rects, rect_count * sizeof(rects[0]));
	stats_out->version = 3;
	stats_out->frames_received = env->present_calls;
	stats_out->frames_flipped = env->present_calls;
	return 0;
}

static const struct macrdnad_display_ops g_ops = {
	hw_status,                                                         /* status */
	nullptr,                                                           /* probe */
	nullptr,                                                           /* modes */
	nullptr,                                                           /* monitor */
	nullptr,                                                           /* output_on */
	nullptr,                                                           /* output_off */
	nullptr,                                                           /* show_pattern */
	nullptr,                                                           /* stats */
	nullptr,                                                           /* stop */
	hw_surface_alloc, hw_surface_release, hw_surface_present, nullptr, /* attach_client */
	nullptr,                                                           /* scanout */
};

struct SrvCtx {
	int fd;
	struct macrdnad_display *disp;
	struct macrdna_slab_ops slab_ops;
	int owner_id;
};

static void on_req(struct macrdna_peer *peer, const struct macrdna_msg_hdr *hdr,
                   const uint8_t *payload, void *user_ctx)
{
	SrvCtx *sc = static_cast<SrvCtx *>(user_ctx);
	switch (hdr->op) {
	case MACRDNA_OP_DISPLAY_CTRL:
		macrdnad_display_handle_ctrl(sc->disp, peer, hdr->req_id, payload,
		                             hdr->payload_len);
		return;
	case MACRDNA_OP_DISPLAY_SURFACE_ALLOC:
		macrdnad_display_handle_surface_alloc(sc->disp, &sc->slab_ops, peer, &sc->owner_id,
		                                      hdr->req_id, payload, hdr->payload_len);
		return;
	case MACRDNA_OP_DISPLAY_SURFACE_FREE:
		macrdnad_display_handle_surface_free(sc->disp, peer, &sc->owner_id, hdr->req_id,
		                                     payload, hdr->payload_len);
		return;
	case MACRDNA_OP_DISPLAY_PRESENT:
		macrdnad_display_handle_present(sc->disp, peer, &sc->owner_id, hdr->req_id, payload,
		                                hdr->payload_len);
		return;
	default:
		(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, -MACRDNA_LX_ENOTTY,
		                                nullptr, 0);
		return;
	}
}

static void on_disc(struct macrdna_peer *, int32_t, void *user_ctx)
{
	SrvCtx *sc = static_cast<SrvCtx *>(user_ctx);
	macrdnad_display_cleanup_owner(sc->disp, &sc->owner_id);
}

static void *srv_main(void *arg)
{
	SrvCtx *sc = static_cast<SrvCtx *>(arg);
	struct macrdna_peer_callbacks cb;
	std::memset(&cb, 0, sizeof(cb));
	cb.on_request = on_req;
	cb.on_disconnect = on_disc;
	(void)macrdna_peer_serve(sc->fd, &sc->slab_ops, &cb, sc);
	return nullptr;
}

struct Harness {
	Env env;
	SrvCtx sc;
	struct macrdnad_display *disp;
	pthread_t th;
	macrdna_disp_client_t *cli;
};

static void harness_start(Harness *h)
{
	std::memset(h, 0, sizeof(*h));
	h->env.next_iova = 0x10000000ULL;

	struct macrdna_slab_pool_config pcfg;
	std::memset(&pcfg, 0, sizeof(pcfg));
	pcfg.initial_slabs = 2;
	pcfg.max_slabs = 4;
	pcfg.slab_size_bytes = 4ULL << 20;
	pcfg.page_size = 16384ULL;
	struct macrdna_slab_allocator_ops aops;
	std::memset(&aops, 0, sizeof(aops));
	aops.ctx = &h->env;
	aops.alloc_slab = alloc_slab;
	CHECK(macrdna_slab_pool_create(&pcfg, &aops, &h->env.pool) == 0);

	h->disp = macrdnad_display_create(&g_ops, &h->env, true);
	CHECK(h->disp != nullptr);

	int sv[2];
	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	h->sc.fd = sv[0];
	h->sc.disp = h->disp;
	h->sc.owner_id = 1;
	h->sc.slab_ops.ctx = &h->env;
	h->sc.slab_ops.va_to_slab = env_va_to_slab;
	h->sc.slab_ops.slab_fd = env_slab_fd;
	CHECK(pthread_create(&h->th, nullptr, srv_main, &h->sc) == 0);
	CHECK(macrdna_disp_client_open_fd(sv[1], 5000, &h->cli) == 0);
}

static void harness_stop(Harness *h)
{
	macrdna_disp_client_close(h->cli);
	pthread_join(h->th, nullptr);
	CHECK(h->env.active_surfaces == 0u);
	struct macrdna_slab_pool_stats st;
	macrdna_slab_pool_get_stats(h->env.pool, &st);
	CHECK(st.used_bytes == 0u);
	macrdnad_display_destroy(h->disp);
	macrdna_slab_pool_destroy(h->env.pool);
}

/* ------------------------------------------------------------------------- */
/* Suite 1: client wrapper round trip                                         */
/* ------------------------------------------------------------------------- */

static void test_client_round_trip(void)
{
	Harness h;
	harness_start(&h);

	/* ctrl: STATUS reaches the daemon and returns its report. */
	struct macrdna_display_ctrl_req creq;
	struct macrdna_display_ctrl_resp cresp;
	std::memset(&creq, 0, sizeof(creq));
	creq.subop = MACRDNA_DISP_STATUS;
	CHECK(macrdna_disp_client_ctrl(h.cli, &creq, &cresp) == 0);
	CHECK(cresp.subop == MACRDNA_DISP_STATUS);
	CHECK(cresp.u.report.hotplug_epoch == 7u);
	CHECK(std::strcmp(cresp.u.report.connector[0].name, "DP-1") == 0);
	creq.subop = MACRDNA_DISP_PROBE; /* no hw op: daemon error is surfaced */
	CHECK(macrdna_disp_client_ctrl(h.cli, &creq, &cresp) == -MACRDNA_LX_EOPNOTSUPP);

	/* alloc: 256x128 BGRA, 256-byte aligned stride, 16 KiB aligned mapping. */
	struct macrdna_disp_surface surf;
	CHECK(macrdna_disp_client_surface_alloc(h.cli, 256, 128, &surf) == 0);
	CHECK(surf.surface_id != 0u && surf.width == 256u && surf.height == 128u);
	CHECK(surf.stride == 1024u && surf.size == 131072u);
	CHECK(surf.cpu_ptr != nullptr);
	CHECK((reinterpret_cast<uintptr_t>(surf.cpu_ptr) & 16383u) == 0u);

	/* The mapping is MAP_SHARED with the daemon-side slab. */
	std::memset(surf.cpu_ptr, 0x5A, 4096);
	static_cast<uint8_t *>(surf.cpu_ptr)[4095] = 0xC3;
	CHECK(std::memcmp(surf.cpu_ptr, h.env.last_cpu, 4096) == 0);
	CHECK(static_cast<uint8_t *>(h.env.last_cpu)[4095] == 0xC3);

	/* present: rects + move are delivered and stats come back. */
	struct macrdna_display_rect_wire rects[2] = {{16, 16, 64, 64}, {100, 50, 8, 8}};
	struct macrdna_display_move_wire move = {0, 64, 256, 32, 0, 0};
	struct macrdna_display_stats_wire stats;
	std::memset(&stats, 0, sizeof(stats));
	CHECK(macrdna_disp_client_present(h.cli, surf.surface_id, rects, 2, &move, 1, 123456789ULL,
	                                  &stats) == 0);
	CHECK(stats.frames_flipped == 1u);
	CHECK(h.env.last_rect_count == 2u && h.env.last_move_count == 1u);
	CHECK(h.env.last_capture_ns == 123456789ULL);
	CHECK(std::memcmp(h.env.last_rects, rects, sizeof(rects)) == 0);

	/* rect-less present is a valid full-surface notification. */
	CHECK(macrdna_disp_client_present(h.cli, surf.surface_id, nullptr, 0, nullptr, 0, 1,
	                                  &stats) == 0);
	CHECK(h.env.last_rect_count == 0u);

	/* daemon-side bounds checks and argument validation. */
	struct macrdna_display_rect_wire oob = {250, 0, 64, 8};
	CHECK(macrdna_disp_client_present(h.cli, surf.surface_id, &oob, 1, nullptr, 0, 1, &stats) ==
	      -MACRDNA_LX_EINVAL);
	CHECK(macrdna_disp_client_present(h.cli, surf.surface_id + 99u, rects, 1, nullptr, 0, 1,
	                                  &stats) == -MACRDNA_LX_ENOENT);
	CHECK(macrdna_disp_client_present(h.cli, surf.surface_id, nullptr, 1, nullptr, 0, 1,
	                                  &stats) == -MACRDNA_LX_EINVAL);
	CHECK(macrdna_disp_client_present(h.cli, 0, rects, 1, nullptr, 0, 1, &stats) ==
	      -MACRDNA_LX_EINVAL);
	struct macrdna_disp_surface none;
	CHECK(macrdna_disp_client_surface_alloc(h.cli, 0, 128, &none) == -MACRDNA_LX_EINVAL);
	CHECK(h.env.active_surfaces == 1u);
	CHECK(macrdna_disp_client_surface_free(h.cli, &surf) == 0);

	/* free: unmaps, releases in the daemon, zeroes the descriptor, is idempotent. */
	CHECK(macrdna_disp_client_surface_alloc(h.cli, 256, 128, &surf) == 0);
	CHECK(h.env.active_surfaces == 1u);
	CHECK(macrdna_disp_client_surface_free(h.cli, &surf) == 0);
	CHECK(surf.surface_id == 0u && surf.cpu_ptr == nullptr && surf.size == 0u);
	CHECK(h.env.active_surfaces == 0u);
	CHECK(macrdna_disp_client_surface_free(h.cli, &surf) == 0);

	/* A surface left live is reclaimed when the client disconnects. */
	CHECK(macrdna_disp_client_surface_alloc(h.cli, 64, 64, &surf) == 0);
	CHECK(h.env.active_surfaces == 1u);
	CHECK(munmap(surf.cpu_ptr, static_cast<size_t>(surf.size)) == 0);

	harness_stop(&h);
	std::printf("  [client_round_trip] PASS\n");
}

/* ------------------------------------------------------------------------- */
/* Suite 2: Metal dirty-rect blit into a zero-copy slab surface               */
/* ------------------------------------------------------------------------- */

static constexpr uint32_t kW = 640;
static constexpr uint32_t kH = 360;
static constexpr uint32_t kSentinel = 0xA5A5A5A5u;

static uint32_t expected_pixel(uint32_t x, uint32_t y)
{
	const uint32_t b = x & 0xFFu;
	const uint32_t g = y & 0xFFu;
	const uint32_t r = (((x / 8u) + (y / 8u)) & 1u) ? 0xF0u : 0x0Fu;
	return b | (g << 8) | (r << 16) | (0xFFu << 24); /* BGRA little-endian */
}

static IOSurfaceRef make_pattern_surface(uint32_t pixel_format)
{
	IOSurfaceRef io = nullptr;
	@autoreleasepool {
		NSDictionary *props = @{
			(id)kIOSurfaceWidth : @(kW),
			(id)kIOSurfaceHeight : @(kH),
			(id)kIOSurfaceBytesPerElement : @(4),
			(id)kIOSurfacePixelFormat : @(pixel_format),
		};
		io = IOSurfaceCreate((CFDictionaryRef)props);
	}
	CHECK(io != nullptr);
	CHECK(IOSurfaceLock(io, 0, nullptr) == kIOReturnSuccess);
	uint8_t *base = static_cast<uint8_t *>(IOSurfaceGetBaseAddress(io));
	const size_t bpr = IOSurfaceGetBytesPerRow(io);
	for (uint32_t y = 0; y < kH; y++) {
		uint32_t *row = reinterpret_cast<uint32_t *>(base + static_cast<size_t>(y) * bpr);
		for (uint32_t x = 0; x < kW; x++)
			row[x] = expected_pixel(x, y);
	}
	CHECK(IOSurfaceUnlock(io, 0, nullptr) == kIOReturnSuccess);
	return io;
}

struct FreeCtx {
	macrdna_disp_client_t *cli;
	struct macrdna_disp_surface *surf;
	int calls;
};

static void backing_free(void *ctx, void *, size_t)
{
	FreeCtx *fc = static_cast<FreeCtx *>(ctx);
	fc->calls++;
	CHECK(macrdna_disp_client_surface_free(fc->cli, fc->surf) == 0);
}

static bool in_any_rect(const struct macrdna_display_rect_wire *r, uint32_t n, uint32_t x,
                        uint32_t y)
{
	for (uint32_t i = 0; i < n; i++)
		if (x >= r[i].x && x < r[i].x + r[i].width && y >= r[i].y &&
		    y < r[i].y + r[i].height)
			return true;
	return false;
}

/* Every byte of the surface mapping must match the model; padding stays sentinel. */
static void verify_surface(const struct macrdna_disp_surface &s,
                           const struct macrdna_display_rect_wire *clipped, uint32_t n, bool full)
{
	const uint8_t *base = static_cast<const uint8_t *>(s.cpu_ptr);
	for (uint32_t y = 0; y < kH; y++) {
		const uint32_t *row = reinterpret_cast<const uint32_t *>(
			base + static_cast<size_t>(y) * s.stride);
		for (uint32_t x = 0; x < kW; x++) {
			const bool written = full || in_any_rect(clipped, n, x, y);
			const uint32_t want = written ? expected_pixel(x, y) : kSentinel;
			if (row[x] != want) {
				std::fprintf(stderr,
				             "pixel mismatch at (%u,%u): got %08x want %08x\n", x,
				             y, row[x], want);
				std::abort();
			}
		}
		for (uint32_t x = kW; x < s.stride / 4u; x++)
			CHECK(row[x] == kSentinel); /* row padding is never touched */
	}
	const uint32_t *tail =
		reinterpret_cast<const uint32_t *>(base + static_cast<size_t>(kH) * s.stride);
	for (size_t i = 0; i < (s.size - static_cast<size_t>(kH) * s.stride) / 4u; i++)
		CHECK(tail[i] == kSentinel);
}

static void test_metal_dirty_rect_blit(void)
{
	macrdna_metal_ctx_t *mctx = nullptr;
	CHECK(macrdna_metal_ctx_create(&mctx) == 0);

	Harness h;
	harness_start(&h);

	struct macrdna_disp_surface surf;
	CHECK(macrdna_disp_client_surface_alloc(h.cli, kW, kH, &surf) == 0);
	CHECK(surf.stride == 2560u);
	std::memset(surf.cpu_ptr, 0xA5, static_cast<size_t>(surf.size));

	FreeCtx fc = {h.cli, &surf, 0};
	macrdna_display_blit_target_t *tgt = nullptr;
	CHECK(macrdna_display_blit_target_create(mctx, surf.cpu_ptr, static_cast<size_t>(surf.size),
	                                         kW, kH, surf.stride, backing_free, &fc,
	                                         &tgt) == 0);
	CHECK(tgt != nullptr);

	IOSurfaceRef src = make_pattern_surface('BGRA');

	/* Third rect hangs off the bottom-right edge and must be clipped. */
	const struct macrdna_display_rect_wire dirty[3] = {
		{16, 8, 100, 50}, {300, 200, 64, 90}, {600, 340, 100, 100}};
	const struct macrdna_display_rect_wire clipped[3] = {
		{16, 8, 100, 50}, {300, 200, 64, 90}, {600, 340, 40, 20}};
	CHECK(macrdna_display_blit_dirty_rects(mctx, tgt, src, dirty, 3) == 0);
	verify_surface(surf, clipped, 3, false);

	/* The daemon-side slab view is byte-identical to what the host wrote. */
	CHECK(std::memcmp(surf.cpu_ptr, h.env.last_cpu, static_cast<size_t>(surf.size)) == 0);

	/* A present for those rects reaches the daemon unchanged. */
	struct macrdna_display_stats_wire stats;
	CHECK(macrdna_disp_client_present(h.cli, surf.surface_id, clipped, 3, nullptr, 0, 42,
	                                  &stats) == 0);
	CHECK(h.env.last_rect_count == 3u);

	/* Fully out-of-bounds rects are dropped without touching memory. */
	const struct macrdna_display_rect_wire away = {kW + 8, 0, 16, 16};
	CHECK(macrdna_display_blit_dirty_rects(mctx, tgt, src, &away, 1) == 0);
	verify_surface(surf, clipped, 3, false);

	/* rect_count == 0 copies the whole overlap. */
	CHECK(macrdna_display_blit_dirty_rects(mctx, tgt, src, nullptr, 0) == 0);
	verify_surface(surf, nullptr, 0, true);

	/* Argument and format validation. */
	CHECK(macrdna_display_blit_dirty_rects(nullptr, tgt, src, dirty, 3) == -EINVAL);
	CHECK(macrdna_display_blit_dirty_rects(mctx, nullptr, src, dirty, 3) == -EINVAL);
	CHECK(macrdna_display_blit_dirty_rects(mctx, tgt, nullptr, dirty, 3) == -EINVAL);
	CHECK(macrdna_display_blit_dirty_rects(mctx, tgt, src, nullptr, 3) == -EINVAL);
	IOSurfaceRef gray = make_pattern_surface('L008');
	CHECK(macrdna_display_blit_dirty_rects(mctx, tgt, gray, dirty, 3) == -EINVAL);
	CFRelease(gray);

	/* Rejected targets never invoke backing_free (caller keeps ownership). */
	macrdna_display_blit_target_t *bad = nullptr;
	CHECK(macrdna_display_blit_target_create(mctx, surf.cpu_ptr, static_cast<size_t>(surf.size),
	                                         kW, kH, kW * 4u + 4u, backing_free, &fc,
	                                         &bad) == -EINVAL);
	CHECK(bad == nullptr);
	CHECK(macrdna_display_blit_target_create(mctx, static_cast<uint8_t *>(surf.cpu_ptr) + 4096,
	                                         static_cast<size_t>(surf.size) - 16384u, kW, 100,
	                                         surf.stride, backing_free, &fc, &bad) == -EINVAL);
	CHECK(bad == nullptr);
	CHECK(macrdna_display_blit_target_create(mctx, surf.cpu_ptr, 16384u, kW, kH, surf.stride,
	                                         backing_free, &fc, &bad) == -EINVAL);
	CHECK(bad == nullptr && fc.calls == 0);

	/* Reverse teardown: texture -> buffer -> backing_free (unmap + daemon free). */
	CFRelease(src);
	CHECK(h.env.active_surfaces == 1u);
	CHECK(macrdna_display_blit_target_destroy(tgt) == 0);
	CHECK(fc.calls == 1);
	CHECK(surf.surface_id == 0u && surf.cpu_ptr == nullptr);
	CHECK(h.env.active_surfaces == 0u);
	CHECK(macrdna_display_blit_target_destroy(nullptr) == 0);

	harness_stop(&h);
	macrdna_metal_ctx_destroy(mctx);
	std::printf("  [metal_dirty_rect_blit] PASS\n");
}

/* ------------------------------------------------------------------------- */
/* Pure-logic helpers shared by suites 3-5                                    */
/* ------------------------------------------------------------------------- */

static struct macrdna_display_box mkbox(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
	struct macrdna_display_box b = {x0, y0, x1, y1};
	return b;
}

static bool box_is(const struct macrdna_display_box &b, uint32_t x0, uint32_t y0, uint32_t x1,
                   uint32_t y1)
{
	return b.x0 == x0 && b.y0 == y0 && b.x1 == x1 && b.y1 == y1;
}

static bool box_eq(const struct macrdna_display_box &a, const struct macrdna_display_box &b)
{
	return box_is(a, b.x0, b.y0, b.x1, b.y1);
}

static bool box_has(const struct macrdna_display_box &b, uint32_t x, uint32_t y)
{
	return x >= b.x0 && x < b.x1 && y >= b.y0 && y < b.y1;
}

/* Deterministic pseudo-random sequence (the high bits of a linear congruential generator). */
static uint32_t lcg(uint32_t *state)
{
	*state = *state * 1664525u + 1013904223u;
	return *state >> 8;
}

static struct macrdna_display_stats_wire stats_of(uint64_t received, uint64_t flipped,
                                                  uint64_t replaced)
{
	struct macrdna_display_stats_wire st;
	std::memset(&st, 0, sizeof(st));
	st.version = 3;
	st.frames_received = received;
	st.frames_flipped = flipped;
	st.frames_replaced = replaced;
	return st;
}

/* ------------------------------------------------------------------------- */
/* Suite 3: dirty-rect clipping and coalescing                                */
/* ------------------------------------------------------------------------- */

static void test_box_clip(void)
{
	struct macrdna_display_box b;

	const struct macrdna_display_rect_wire inside = {10, 20, 30, 40};
	CHECK(macrdna_display_box_clip(&inside, 100, 100, &b) && box_is(b, 10, 20, 40, 60));
	const struct macrdna_display_rect_wire edge = {90, 95, 30, 40};
	CHECK(macrdna_display_box_clip(&edge, 100, 100, &b) && box_is(b, 90, 95, 100, 100));
	const struct macrdna_display_rect_wire last_pixel = {99, 99, 1, 1};
	CHECK(macrdna_display_box_clip(&last_pixel, 100, 100, &b) && box_is(b, 99, 99, 100, 100));
	const struct macrdna_display_rect_wire off_x = {100, 0, 5, 5};
	CHECK(!macrdna_display_box_clip(&off_x, 100, 100, &b));
	const struct macrdna_display_rect_wire off_y = {0, 100, 5, 5};
	CHECK(!macrdna_display_box_clip(&off_y, 100, 100, &b));
	const struct macrdna_display_rect_wire no_width = {5, 5, 0, 5};
	CHECK(!macrdna_display_box_clip(&no_width, 100, 100, &b));
	const struct macrdna_display_rect_wire no_height = {5, 5, 5, 0};
	CHECK(!macrdna_display_box_clip(&no_height, 100, 100, &b));

	/* x + width must not wrap 32 bits: an enormous extent clips to the surface, it is not dropped. */
	const struct macrdna_display_rect_wire huge = {60, 40, 0xFFFFFFF0u, 0xFFFFFFF0u};
	CHECK(macrdna_display_box_clip(&huge, 100, 100, &b) && box_is(b, 60, 40, 100, 100));
	const struct macrdna_display_rect_wire far_off = {0xFFFFFFF0u, 0xFFFFFFF0u, 0x40u, 0x40u};
	CHECK(!macrdna_display_box_clip(&far_off, 100, 100, &b));

	/* Exhaustive against a pixel-by-pixel model on a small surface. */
	constexpr uint32_t W = 6, H = 5;
	for (uint32_t x = 0; x <= 7; x++)
		for (uint32_t y = 0; y <= 6; y++)
			for (uint32_t w = 0; w <= 8; w++)
				for (uint32_t h = 0; h <= 8; h++) {
					const struct macrdna_display_rect_wire r = {x, y, w, h};
					uint32_t lo_x = UINT32_MAX, lo_y = UINT32_MAX, hi_x = 0,
						 hi_y = 0;
					bool any = false;
					for (uint32_t py = 0; py < H; py++)
						for (uint32_t px = 0; px < W; px++) {
							if (px < x || px >= x + w || py < y ||
							    py >= y + h)
								continue;
							any = true;
							lo_x = std::min(lo_x, px);
							lo_y = std::min(lo_y, py);
							hi_x = std::max(hi_x, px);
							hi_y = std::max(hi_y, py);
						}
					const bool got = macrdna_display_box_clip(&r, W, H, &b);
					CHECK(got == any);
					if (any)
						CHECK(box_is(b, lo_x, lo_y, hi_x + 1u, hi_y + 1u));
				}

	/*
	 * Floating-point dirty rects grow outward to whole pixels: the box is exactly the
	 * set of pixels the rect overlaps with positive area (quarter-pixel steps are exact).
	 */
	for (int ix = -8; ix <= 28; ix++)
		for (int iy = -8; iy <= 28; iy++)
			for (int iw = 1; iw <= 16; iw++)
				for (int ih = 1; ih <= 16; ih++) {
					const double x = ix / 4.0, y = iy / 4.0, w = iw / 4.0,
						     h = ih / 4.0;
					uint32_t lo_x = UINT32_MAX, lo_y = UINT32_MAX, hi_x = 0,
						 hi_y = 0;
					bool any = false;
					for (uint32_t py = 0; py < H; py++)
						for (uint32_t px = 0; px < W; px++) {
							if (!(x < px + 1.0 && x + w > px &&
							      y < py + 1.0 && y + h > py))
								continue;
							any = true;
							lo_x = std::min(lo_x, px);
							lo_y = std::min(lo_y, py);
							hi_x = std::max(hi_x, px);
							hi_y = std::max(hi_y, py);
						}
					const bool got =
						macrdna_display_box_clip_f(x, y, w, h, W, H, &b);
					CHECK(got == any);
					if (any)
						CHECK(box_is(b, lo_x, lo_y, hi_x + 1u, hi_y + 1u));
				}

	/* Whatever a capture reports, a box is never empty and never leaves the surface. */
	const double odd[] = {-INFINITY, -1e300, -1e10, -1.5, -0.0,  0.0,      0.5,
	                      1.0,       99.5,   100.0, 1e10, 1e300, INFINITY, NAN};
	for (double x : odd)
		for (double y : odd)
			for (double w : odd)
				for (double h : odd) {
					struct macrdna_display_box f;
					if (macrdna_display_box_clip_f(x, y, w, h, 100, 80, &f))
						CHECK(f.x0 < f.x1 && f.x1 <= 100u && f.y0 < f.y1 &&
						      f.y1 <= 80u);
				}

	std::printf("  [box_clip] PASS\n");
}

static void test_damage_coalescing(void)
{
	struct macrdna_display_damage d;
	struct macrdna_display_rect_wire out[MACRDNA_DISPLAY_MAX_RECTS];

	macrdna_display_damage_init(&d);
	CHECK(macrdna_display_damage_rects(&d, out) == 0u);

	/* Up to MACRDNA_DISPLAY_MAX_RECTS boxes go out one rect each, in order. */
	for (uint32_t i = 0; i < MACRDNA_DISPLAY_MAX_RECTS; i++)
		macrdna_display_damage_add(&d, mkbox(i, 2u * i, i + 3u, 2u * i + 5u));
	CHECK(d.count == MACRDNA_DISPLAY_MAX_RECTS);
	CHECK(macrdna_display_damage_rects(&d, out) == MACRDNA_DISPLAY_MAX_RECTS);
	for (uint32_t i = 0; i < MACRDNA_DISPLAY_MAX_RECTS; i++)
		CHECK(out[i].x == i && out[i].y == 2u * i && out[i].width == 3u &&
		      out[i].height == 5u);
	CHECK(box_is(d.bbox, 0, 0, MACRDNA_DISPLAY_MAX_RECTS + 2u,
	             2u * MACRDNA_DISPLAY_MAX_RECTS + 3u));

	/* One more and the frame collapses to its bounding box, which still covers every box. */
	macrdna_display_damage_add(&d, mkbox(200, 100, 210, 110));
	CHECK(d.count == MACRDNA_DISPLAY_MAX_RECTS + 1u);
	CHECK(macrdna_display_damage_rects(&d, out) == 1u);
	CHECK(out[0].x == 0u && out[0].y == 0u && out[0].width == 210u &&
	      out[0].height == 2u * MACRDNA_DISPLAY_MAX_RECTS + 3u);

	/* A burst far beyond the wire limit keeps only what it can emit, and still covers it all. */
	macrdna_display_damage_init(&d);
	for (uint32_t i = 0; i < 5000u; i++)
		macrdna_display_damage_add(&d, mkbox(i % 97u, i % 53u, i % 97u + 1u, i % 53u + 1u));
	CHECK(d.count == 5000u);
	CHECK(macrdna_display_damage_rects(&d, out) == 1u);
	CHECK(out[0].x == 0u && out[0].y == 0u && out[0].width == 97u && out[0].height == 53u);

	/* A single box passes through untouched. */
	macrdna_display_damage_init(&d);
	macrdna_display_damage_add(&d, mkbox(7, 9, 11, 13));
	CHECK(macrdna_display_damage_rects(&d, out) == 1u);
	CHECK(out[0].x == 7u && out[0].y == 9u && out[0].width == 4u && out[0].height == 4u);

	std::printf("  [damage_coalescing] PASS\n");
}

/* ------------------------------------------------------------------------- */
/* Suite 4: staging-ring damage accumulation                                  */
/* ------------------------------------------------------------------------- */

struct Canvas {
	uint32_t w, h;
	std::vector<uint32_t> px;
	Canvas(uint32_t w_, uint32_t h_, uint32_t fill)
	    : w(w_), h(h_), px(static_cast<size_t>(w_) * h_, fill)
	{
	}
};

static void canvas_copy(Canvas *dst, const Canvas &src, const struct macrdna_display_box &b)
{
	for (uint32_t y = b.y0; y < b.y1; y++)
		for (uint32_t x = b.x0; x < b.x1; x++)
			dst->px[static_cast<size_t>(y) * dst->w + x] =
				src.px[static_cast<size_t>(y) * src.w + x];
}

static void test_ring_damage_accumulation(void)
{
	constexpr uint32_t W = 64, H = 48, N = 3;
	struct macrdna_display_ring ring;
	macrdna_display_ring_init(&ring, N);

	Canvas newest(W, H, 0u);
	std::vector<Canvas> slot(N, Canvas(W, H, 0xDEADBEEFu));
	/* What each slot still owes the newest frame, tracked independently of the ring. */
	bool owed_stale[N] = {true, true, true};
	bool owed_any[N] = {false, false, false};
	struct macrdna_display_box owed[N] = {};

	uint32_t rng = 7u, expect_next = 0u, partial_blits = 0u, whole_blits = 0u;
	for (uint32_t frame = 1; frame <= 600u; frame++) {
		/* The captured frame changes inside one box (every 50th frame: everywhere). */
		struct macrdna_display_box dmg = mkbox(0, 0, W, H);
		if (frame % 50u != 0u) {
			const uint32_t x0 = lcg(&rng) % W;
			const uint32_t y0 = lcg(&rng) % H;
			const uint32_t dx = lcg(&rng) % (W - x0);
			const uint32_t dy = lcg(&rng) % (H - y0);
			dmg = mkbox(x0, y0, x0 + 1u + dx, y0 + 1u + dy);
		}
		for (uint32_t y = dmg.y0; y < dmg.y1; y++)
			for (uint32_t x = dmg.x0; x < dmg.x1; x++)
				newest.px[y * W + x] = (frame * 0x01010101u) ^ ((x << 8) | y);

		for (uint32_t s = 0; s < N; s++) {
			if (owed_stale[s])
				continue;
			owed[s] = owed_any[s] ? macrdna_display_box_union(owed[s], dmg) : dmg;
			owed_any[s] = true;
		}
		macrdna_display_ring_add_damage(&ring, dmg);

		/* An up-to-date slot differs from the newest frame only inside what it owes. */
		for (uint32_t s = 0; s < N; s++) {
			if (owed_stale[s])
				continue;
			for (uint32_t y = 0; y < H; y++)
				for (uint32_t x = 0; x < W; x++)
					if (slot[s].px[y * W + x] != newest.px[y * W + x])
						CHECK(owed_any[s] && box_has(owed[s], x, y));
		}

		uint32_t idx = 0;
		CHECK(macrdna_display_ring_acquire(&ring, &idx));
		CHECK(idx == expect_next);
		expect_next = (idx + 1u) % N;

		struct macrdna_display_box region;
		const bool partial = macrdna_display_ring_region(&ring, idx, &region);
		CHECK(partial == !owed_stale[idx]);
		if (partial) {
			CHECK(box_eq(region, owed[idx]));
			canvas_copy(&slot[idx], newest, region);
			partial_blits++;
		} else {
			canvas_copy(&slot[idx], newest, mkbox(0, 0, W, H));
			whole_blits++;
		}

		if (frame % 41u == 0u) {
			/* The blit failed: no slot can be trusted to hold the newest frame. */
			macrdna_display_ring_invalidate(&ring);
			for (uint32_t s = 0; s < N; s++) {
				owed_stale[s] = true;
				owed_any[s] = false;
			}
			continue;
		}
		macrdna_display_ring_written(&ring, idx);
		owed_stale[idx] = false;
		owed_any[idx] = false;
		CHECK(slot[idx].px == newest.px);
	}
	CHECK(partial_blits > 300u);
	CHECK(whole_blits >= 3u);

	std::printf("  [ring_damage_accumulation] PASS\n");
}

/* ------------------------------------------------------------------------- */
/* Suite 5: staging-ring in-flight tracking                                   */
/* ------------------------------------------------------------------------- */

/*
 * macrdnad's present path as the ring has to see it: a one-frame mailbox in
 * front of a worker that takes a frame, copies it, and flips it, in arrival
 * order, with at most two frames taken and not yet flipped.
 */
struct DaemonModel {
	int mailbox = -1;
	std::deque<int> flight; /* taken, not flipped yet: oldest first */
	uint64_t received = 0, flipped = 0, replaced = 0;

	struct macrdna_display_stats_wire stats() const
	{
		return stats_of(received, flipped, replaced);
	}
	void present(int slot)
	{
		if (mailbox >= 0)
			replaced++;
		mailbox = slot;
		received++;
	}
	bool take()
	{
		if (mailbox < 0 || flight.size() >= 2)
			return false;
		flight.push_back(mailbox);
		mailbox = -1;
		return true;
	}
	bool flip()
	{
		if (flight.empty())
			return false;
		flight.pop_front();
		flipped++;
		return true;
	}
	/* The daemon holds this slot's surface: waiting in the mailbox or being copied. */
	bool reads(int slot) const
	{
		return mailbox == slot ||
		       std::find(flight.begin(), flight.end(), slot) != flight.end();
	}
};

static void run_ring_model(uint32_t nslots, uint32_t arrival_weight, uint32_t seed)
{
	struct macrdna_display_ring ring;
	macrdna_display_ring_init(&ring, nslots);
	DaemonModel dm;
	uint32_t rng = seed, waits = 0u;

	/* Each step: a frame arrives, the worker takes or flips one, or the host polls. */
	const uint32_t total = arrival_weight + 8u + 8u + 2u;
	for (uint32_t step = 0; step < 100000u; step++) {
		const uint32_t ev = lcg(&rng) % total;
		if (ev < arrival_weight) {
			uint32_t idx = 0u;
			bool got = macrdna_display_ring_acquire(&ring, &idx);
			if (!got) {
				/* Saturated: poll the counters and let the daemon run, as the agent does. */
				waits++;
				for (uint32_t spin = 0; !got && spin < 64u; spin++) {
					const struct macrdna_display_stats_wire st = dm.stats();
					CHECK(macrdna_display_ring_observe(&ring, &st));
					got = macrdna_display_ring_acquire(&ring, &idx);
					if (!got && !dm.flip())
						CHECK(dm.take());
				}
				CHECK(got);
			}
			/* The property: never rewrite a slot the daemon can still read. */
			CHECK(!dm.reads(static_cast<int>(idx)));
			dm.present(static_cast<int>(idx));
			const struct macrdna_display_stats_wire st = dm.stats();
			CHECK(macrdna_display_ring_presented(&ring, idx, &st));
		} else if (ev < arrival_weight + 8u) {
			(void)dm.take();
		} else if (ev < arrival_weight + 16u) {
			(void)dm.flip();
		} else {
			const struct macrdna_display_stats_wire st = dm.stats();
			CHECK(macrdna_display_ring_observe(&ring, &st));
		}
	}

	/* Once the daemon has drained and the host has looked, every slot is free again. */
	while (dm.flip() || dm.take()) {}
	const struct macrdna_display_stats_wire st = dm.stats();
	CHECK(macrdna_display_ring_observe(&ring, &st));
	std::vector<bool> seen(nslots, false);
	for (uint32_t i = 0; i < nslots; i++) {
		uint32_t idx = 0u;
		CHECK(macrdna_display_ring_acquire(&ring, &idx));
		CHECK(idx < nslots && !seen[idx]);
		seen[idx] = true;
	}
	/*
	 * The daemon holds at most three frames (one in the mailbox, two in the worker), so a
	 * ring of four never has to wait, while a shallower one must have been saturated by
	 * the busier schedules, with frames dropped from the mailbox along the way.
	 */
	if (nslots >= 4u)
		CHECK(waits == 0u);
	else if (arrival_weight >= 8u)
		CHECK(waits > 0u && dm.replaced > 0u);
}

static void test_ring_in_flight_model(void)
{
	for (uint32_t nslots = 2; nslots <= 4; nslots++)
		for (uint32_t weight : {3u, 8u, 16u})
			run_ring_model(nslots, weight, 99u + nslots * 31u + weight);
	std::printf("  [ring_in_flight_model] PASS\n");
}

static void test_ring_in_flight_scenarios(void)
{
	uint32_t idx = 0u;

	/*
	 * Frame 2 is replaced in the mailbox while frame 1 is still being copied.
	 * The counters then read received=3 flipped=0 replaced=1, but the replaced credit
	 * belongs to frame 2: slot 0 stays off limits and slot 1 is free at once.
	 */
	{
		struct macrdna_display_ring ring;
		macrdna_display_ring_init(&ring, 3);
		DaemonModel dm;
		struct macrdna_display_stats_wire st;

		CHECK(macrdna_display_ring_acquire(&ring, &idx) && idx == 0u);
		dm.present(0);
		st = dm.stats();
		CHECK(macrdna_display_ring_presented(&ring, 0, &st));
		CHECK(dm.take());

		CHECK(macrdna_display_ring_acquire(&ring, &idx) && idx == 1u);
		dm.present(1);
		st = dm.stats();
		CHECK(macrdna_display_ring_presented(&ring, 1, &st));

		CHECK(macrdna_display_ring_acquire(&ring, &idx) && idx == 2u);
		dm.present(2);
		st = dm.stats();
		CHECK(st.frames_received == 3u && st.frames_flipped == 0u &&
		      st.frames_replaced == 1u);
		CHECK(macrdna_display_ring_presented(&ring, 2, &st));

		CHECK(macrdna_display_ring_acquire(&ring, &idx) && idx == 1u);

		/* The worker finishes frame 1: its slot frees, the mailbox frame's does not. */
		CHECK(dm.flip());
		st = dm.stats();
		CHECK(macrdna_display_ring_observe(&ring, &st));
		CHECK(macrdna_display_ring_acquire(&ring, &idx) && idx == 0u);
	}

	/* With the worker one flip behind and three frames in the daemon, no slot is free. */
	{
		struct macrdna_display_ring ring;
		macrdna_display_ring_init(&ring, 3);
		DaemonModel dm;
		struct macrdna_display_stats_wire st;
		for (uint32_t s = 0; s < 3u; s++) {
			CHECK(macrdna_display_ring_acquire(&ring, &idx) && idx == s);
			dm.present(static_cast<int>(s));
			st = dm.stats();
			CHECK(macrdna_display_ring_presented(&ring, s, &st));
			if (s < 2u)
				CHECK(dm.take());
		}
		CHECK(st.frames_received == 3u && st.frames_flipped == 0u &&
		      st.frames_replaced == 0u);
		CHECK(!macrdna_display_ring_acquire(&ring, &idx));

		CHECK(dm.flip());
		st = dm.stats();
		CHECK(macrdna_display_ring_observe(&ring, &st));
		CHECK(macrdna_display_ring_acquire(&ring, &idx) &&
		      idx == 0u); /* only the oldest frees */
	}

	/* Counters that cannot describe the pipeline are refused and leave the ring untouched. */
	{
		struct macrdna_display_ring ring;
		macrdna_display_ring_init(&ring, 3);
		struct macrdna_display_stats_wire st;

		st = stats_of(1, 2, 0); /* more flipped than received */
		CHECK(!macrdna_display_ring_presented(&ring, 0, &st));
		st = stats_of(2, 1, 2); /* more replaced than are left unflipped */
		CHECK(!macrdna_display_ring_presented(&ring, 0, &st));
		st = stats_of(2, 0, 2); /* the frame just accepted cannot already be replaced */
		CHECK(!macrdna_display_ring_presented(&ring, 0, &st));
		st = stats_of(0, 0, 0); /* a successful present always counts itself */
		CHECK(!macrdna_display_ring_presented(&ring, 0, &st));

		st = stats_of(5, 3, 1);
		CHECK(macrdna_display_ring_presented(&ring, 0, &st));
		st = stats_of(4, 3, 1); /* received went backwards: the output restarted */
		CHECK(!macrdna_display_ring_observe(&ring, &st));
		st = stats_of(5, 2, 1);
		CHECK(!macrdna_display_ring_observe(&ring, &st));
		st = stats_of(5, 3, 0);
		CHECK(!macrdna_display_ring_observe(&ring, &st));
		CHECK(macrdna_display_ring_acquire(&ring, &idx) &&
		      idx == 1u); /* slot 0 still held */
		st = stats_of(6, 4, 1);
		CHECK(macrdna_display_ring_observe(&ring, &st));
		CHECK(macrdna_display_ring_acquire(&ring, &idx) && idx == 2u);
		CHECK(macrdna_display_ring_acquire(&ring, &idx) &&
		      idx == 0u); /* frame 4 flipped: free */
	}

	/*
	 * Another presenter slipped a frame in (received advanced by two): the frame that was
	 * replaced is not necessarily ours, so the previous slot waits for the flip counter.
	 * Without the intruder the same counters free it at once.
	 */
	for (uint32_t intruder = 0; intruder <= 1u; intruder++) {
		struct macrdna_display_ring ring;
		macrdna_display_ring_init(&ring, 3);
		struct macrdna_display_stats_wire st = stats_of(10, 8, 0);
		CHECK(macrdna_display_ring_presented(&ring, 0, &st));
		st = stats_of(11 + intruder, 8, 1);
		CHECK(macrdna_display_ring_presented(&ring, 1, &st));
		CHECK(macrdna_display_ring_acquire(&ring, &idx));
		CHECK(idx == (intruder ? 2u : 0u));
	}

	/* The slot count is clamped to what the ring can hold. */
	{
		struct macrdna_display_ring ring;
		macrdna_display_ring_init(&ring, 0);
		CHECK(ring.nslots == 1u);
		macrdna_display_ring_init(&ring, 1000);
		CHECK(ring.nslots == MACRDNA_DISPLAY_RING_MAX);
	}

	std::printf("  [ring_in_flight_scenarios] PASS\n");
}

/* ------------------------------------------------------------------------- */
/* Suite 6: mirrored refresh rate                                             */
/* ------------------------------------------------------------------------- */

static void mode_at(struct macrdna_display_modes_wire *m, uint32_t i, uint16_t w, uint16_t h,
                    uint32_t mhz, uint32_t flags)
{
	m->mode[i].width = w;
	m->mode[i].height = h;
	m->mode[i].refresh_mhz = mhz;
	m->mode[i].flags = flags;
}

static void test_resolve_refresh(void)
{
	struct macrdna_display_modes_wire m;
	std::memset(&m, 0, sizeof(m));

	/* A connector that reports its rate wins: whole Hz are scaled, mHz are kept. */
	CHECK(macrdna_display_resolve_refresh_mhz(60, nullptr, 1920, 1080) == 60000u);
	CHECK(macrdna_display_resolve_refresh_mhz(144, &m, 2560, 1440) == 144000u);
	CHECK(macrdna_display_resolve_refresh_mhz(59940, nullptr, 1920, 1080) == 59940u);

	/* Unreported: the progressive mode of that size, the preferred one first. */
	m.count = 5;
	mode_at(&m, 0, 1920, 1080, 30000, MACRDNA_DISPLAY_MODE_INTERLACE);
	mode_at(&m, 1, 1280, 720, 75000, MACRDNA_DISPLAY_MODE_PREFERRED);
	mode_at(&m, 2, 1920, 1080, 50000, 0);
	mode_at(&m, 3, 1920, 1080, 120000, MACRDNA_DISPLAY_MODE_PREFERRED);
	mode_at(&m, 4, 1920, 1080, 60000, 0);
	CHECK(macrdna_display_resolve_refresh_mhz(0, &m, 1920, 1080) == 120000u);
	m.mode[3].flags = 0;
	CHECK(macrdna_display_resolve_refresh_mhz(0, &m, 1920, 1080) == 50000u); /* first match */
	CHECK(macrdna_display_resolve_refresh_mhz(0, &m, 1280, 720) == 75000u);

	/* No usable mode of that size: 60 Hz. Interlaced and zero-rate modes never count. */
	CHECK(macrdna_display_resolve_refresh_mhz(0, &m, 3840, 2160) == 60000u);
	CHECK(macrdna_display_resolve_refresh_mhz(0, nullptr, 1920, 1080) == 60000u);
	m.count = 1;
	CHECK(macrdna_display_resolve_refresh_mhz(0, &m, 1920, 1080) == 60000u);
	mode_at(&m, 0, 1920, 1080, 0, 0);
	CHECK(macrdna_display_resolve_refresh_mhz(0, &m, 1920, 1080) == 60000u);

	/* A count past the table is bounded, not trusted. */
	std::memset(&m, 0, sizeof(m));
	m.count = 0xFFFFFFFFu;
	CHECK(macrdna_display_resolve_refresh_mhz(0, &m, 1920, 1080) == 60000u);

	/* The result is always a valid frame interval: 1..1000 Hz. */
	CHECK(macrdna_display_resolve_refresh_mhz(1, nullptr, 1, 1) == 1000u);
	CHECK(macrdna_display_resolve_refresh_mhz(1001, nullptr, 1, 1) == 1001u);
	CHECK(macrdna_display_resolve_refresh_mhz(0xFFFFFFFFu, nullptr, 1, 1) == 1000000u);
	CHECK(macrdna_display_resolve_refresh_mhz(2000000u, nullptr, 1, 1) == 1000000u);

	std::printf("  [resolve_refresh] PASS\n");
}

/* ------------------------------------------------------------------------- */
/* Suite 7: client rejects an inconsistent surface reply                      */
/* ------------------------------------------------------------------------- */

struct FakeDaemon {
	int fd;
	int frees;
};

/* Answers SURFACE_ALLOC with a stride of 64 bytes whatever the width, and counts frees. */
static void fake_on_req(struct macrdna_peer *peer, const struct macrdna_msg_hdr *hdr,
                        const uint8_t *, void *user_ctx)
{
	FakeDaemon *fd = static_cast<FakeDaemon *>(user_ctx);
	if (hdr->op == MACRDNA_OP_DISPLAY_SURFACE_ALLOC) {
		struct macrdna_display_surface_alloc_resp resp;
		std::memset(&resp, 0, sizeof(resp));
		resp.surface_id = 9;
		resp.stride = 64;
		resp.size = 16384;
		resp.nextents = 1;
		struct macrdna_mmap_extent ext;
		std::memset(&ext, 0, sizeof(ext));
		ext.backing = MACRDNA_RANGE_CPU;
		ext.bytes = 16384;
		struct macrdna_reply_spec spec;
		std::memset(&spec, 0, sizeof(spec));
		spec.op = hdr->op;
		spec.req_id = hdr->req_id;
		spec.part0 = &resp;
		spec.part0_len = sizeof(resp);
		spec.part1 = &ext;
		spec.part1_len = sizeof(ext);
		(void)macrdna_peer_reply(peer, &spec);
		return;
	}
	if (hdr->op == MACRDNA_OP_DISPLAY_SURFACE_FREE)
		fd->frees++;
	(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, 0, nullptr, 0);
}

static void *fake_srv_main(void *arg)
{
	FakeDaemon *fd = static_cast<FakeDaemon *>(arg);
	struct macrdna_peer_callbacks cb;
	std::memset(&cb, 0, sizeof(cb));
	cb.on_request = fake_on_req;
	(void)macrdna_peer_serve(fd->fd, nullptr, &cb, fd);
	return nullptr;
}

static void test_client_rejects_inconsistent_stride(void)
{
	int sv[2];
	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	FakeDaemon fake = {sv[0], 0};
	pthread_t th;
	CHECK(pthread_create(&th, nullptr, fake_srv_main, &fake) == 0);
	macrdna_disp_client_t *cli = nullptr;
	CHECK(macrdna_disp_client_open_fd(sv[1], 5000, &cli) == 0);

	/*
	 * 0x40000001 * 4 wraps to 4 in 32 bits, so a 64-byte stride looked wide enough for a
	 * row; in 64 bits it is far too narrow and the reply is a protocol error.
	 */
	struct macrdna_disp_surface s;
	CHECK(macrdna_disp_client_surface_alloc(cli, 0x40000001u, 1, &s) == -MACRDNA_LX_EPROTO);
	CHECK(s.surface_id == 0u && s.cpu_ptr == nullptr);

	macrdna_disp_client_close(cli);
	pthread_join(th, nullptr);
	CHECK(fake.frees == 1); /* the rejected surface is released in the daemon */

	std::printf("  [client_rejects_inconsistent_stride] PASS\n");
}

int main(void)
{
	test_client_round_trip();
	test_metal_dirty_rect_blit();
	test_box_clip();
	test_damage_coalescing();
	test_ring_damage_accumulation();
	test_ring_in_flight_model();
	test_ring_in_flight_scenarios();
	test_resolve_refresh();
	test_client_rejects_inconsistent_stride();
	std::printf("ALL MACRDNA DISPLAY AGENT SUITES PASSED (9/9)\n");
	return 0;
}
