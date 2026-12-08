/*
 * Offline ASan/UBSan test suite for the macrdna display agent:
 *
 *  1. display client wrapper round trip (ctrl / alloc+map / present / free)
 *     against the daemon's real display handlers served over a socketpair;
 *  2. live Apple Silicon Metal dirty-rect blit from an IOSurface into a
 *     slab-backed staging surface wrapped zero-copy
 *     (MACRDNA_METAL_FLAG_ZERO_COPY_ONLY): bit-exact inside the dirty rects,
 *     untouched outside, with the daemon-side slab view identical, followed
 *     by reverse-order teardown (texture -> buffer -> surface free).
 */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>

#include "macrdna_display_blit.h"
#include "macrdna_display_client.h"
#include "macrdna_metal.h"
#include "macrdna_slab_pool.h"
#include "macrdna_wire.h"
#include "macrdnad_display.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(cond)                                                                   \
	do {                                                                          \
		if (!(cond)) {                                                        \
			std::fprintf(stderr, "CHECK failed %s:%d: %s\n", __FILE__,    \
				     __LINE__, #cond);                                \
			std::abort();                                                 \
		}                                                                     \
	} while (0)

/* ------------------------------------------------------------------------- */
/* Daemon-side harness: real display handlers over a slab pool                */
/* ------------------------------------------------------------------------- */

struct Env {
	struct macrdna_slab_pool *pool;
	uint64_t                  next_iova;
	uint32_t                  active_surfaces;
	uint32_t                  present_calls;
	uint32_t                  last_rect_count;
	uint32_t                  last_move_count;
	uint64_t                  last_capture_ns;
	struct macrdna_display_rect_wire last_rects[MACRDNA_DISPLAY_MAX_RECTS];
	void                     *last_cpu; /* daemon-side view of the last surface */
};

struct HwSurface {
	Env  *env;
	void *cpu_addr;
};

static int alloc_slab(void *ctx, size_t requested_bytes, struct macrdna_slab_backing *out)
{
	Env *env = static_cast<Env *>(ctx);
	char name[64];
	static unsigned seq = 0;
	std::snprintf(name, sizeof(name), "/macrdna_dagent_%d_%u", static_cast<int>(getpid()), ++seq);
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
	out->cpu_base  = static_cast<uint8_t *>(p);
	out->size      = requested_bytes;
	out->shm_fd    = fd;
	out->nsegments = 1;
	out->segments[0].iova = env->next_iova;
	out->segments[0].len  = requested_bytes;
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
	out->connectors    = 1;
	out->hotplug_epoch = 7;
	std::snprintf(out->connector[0].name, sizeof(out->connector[0].name), "DP-1");
	out->connector[0].status = 1;
	return 0;
}

static int hw_surface_alloc(void *hw_ctx, uint32_t, uint32_t, uint32_t, uint64_t aligned_size,
			    void **cpu_out, void **hw_surface_out)
{
	Env *env = static_cast<Env *>(hw_ctx);
	void *cpu = nullptr;
	uint64_t iova = 0;
	if (macrdna_slab_pool_alloc(env->pool, static_cast<size_t>(aligned_size), &cpu, &iova) != 0)
		return -MACRDNA_LX_ENOMEM;
	HwSurface *hs = static_cast<HwSurface *>(std::calloc(1, sizeof(*hs)));
	CHECK(hs != nullptr);
	hs->env      = env;
	hs->cpu_addr = cpu;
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
	stats_out->version        = 3;
	stats_out->frames_received = env->present_calls;
	stats_out->frames_flipped  = env->present_calls;
	return 0;
}

static const struct macrdnad_display_ops g_ops = {
	hw_status,        /* status */
	nullptr,          /* probe */
	nullptr,          /* modes */
	nullptr,          /* monitor */
	nullptr,          /* output_on */
	nullptr,          /* output_off */
	nullptr,          /* show_pattern */
	nullptr,          /* stats */
	nullptr,          /* stop */
	hw_surface_alloc,
	hw_surface_release,
	hw_surface_present,
	nullptr,          /* attach_client */
	nullptr,          /* scanout */
};

struct SrvCtx {
	int                      fd;
	struct macrdnad_display *disp;
	struct macrdna_slab_ops  slab_ops;
	int                      owner_id;
};

static void on_req(struct macrdna_peer *peer, const struct macrdna_msg_hdr *hdr,
		   const uint8_t *payload, void *user_ctx)
{
	SrvCtx *sc = static_cast<SrvCtx *>(user_ctx);
	switch (hdr->op) {
	case MACRDNA_OP_DISPLAY_CTRL:
		macrdnad_display_handle_ctrl(sc->disp, peer, hdr->req_id, payload, hdr->payload_len);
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
	cb.on_request    = on_req;
	cb.on_disconnect = on_disc;
	(void)macrdna_peer_serve(sc->fd, &sc->slab_ops, &cb, sc);
	return nullptr;
}

struct Harness {
	Env                      env;
	SrvCtx                   sc;
	struct macrdnad_display *disp;
	pthread_t                th;
	macrdna_disp_client_t   *cli;
};

static void harness_start(Harness *h)
{
	std::memset(h, 0, sizeof(*h));
	h->env.next_iova = 0x10000000ULL;

	struct macrdna_slab_pool_config pcfg;
	std::memset(&pcfg, 0, sizeof(pcfg));
	pcfg.initial_slabs   = 2;
	pcfg.max_slabs       = 4;
	pcfg.slab_size_bytes = 4ULL << 20;
	pcfg.page_size       = 16384ULL;
	struct macrdna_slab_allocator_ops aops;
	std::memset(&aops, 0, sizeof(aops));
	aops.ctx        = &h->env;
	aops.alloc_slab = alloc_slab;
	CHECK(macrdna_slab_pool_create(&pcfg, &aops, &h->env.pool) == 0);

	h->disp = macrdnad_display_create(&g_ops, &h->env, true);
	CHECK(h->disp != nullptr);

	int sv[2];
	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	h->sc.fd       = sv[0];
	h->sc.disp     = h->disp;
	h->sc.owner_id = 1;
	h->sc.slab_ops.ctx      = &h->env;
	h->sc.slab_ops.va_to_slab = env_va_to_slab;
	h->sc.slab_ops.slab_fd    = env_slab_fd;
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
	CHECK(macrdna_disp_client_present(h.cli, surf.surface_id, nullptr, 0, nullptr, 0, 1, &stats) == 0);
	CHECK(h.env.last_rect_count == 0u);

	/* daemon-side bounds checks and argument validation. */
	struct macrdna_display_rect_wire oob = {250, 0, 64, 8};
	CHECK(macrdna_disp_client_present(h.cli, surf.surface_id, &oob, 1, nullptr, 0, 1, &stats) ==
	      -MACRDNA_LX_EINVAL);
	CHECK(macrdna_disp_client_present(h.cli, surf.surface_id + 99u, rects, 1, nullptr, 0, 1,
					  &stats) == -MACRDNA_LX_ENOENT);
	CHECK(macrdna_disp_client_present(h.cli, surf.surface_id, nullptr, 1, nullptr, 0, 1, &stats) ==
	      -MACRDNA_LX_EINVAL);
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
			(id)kIOSurfaceWidth:           @(kW),
			(id)kIOSurfaceHeight:          @(kH),
			(id)kIOSurfaceBytesPerElement: @(4),
			(id)kIOSurfacePixelFormat:     @(pixel_format),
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
	macrdna_disp_client_t       *cli;
	struct macrdna_disp_surface *surf;
	int                          calls;
};

static void backing_free(void *ctx, void *, size_t)
{
	FreeCtx *fc = static_cast<FreeCtx *>(ctx);
	fc->calls++;
	CHECK(macrdna_disp_client_surface_free(fc->cli, fc->surf) == 0);
}

static bool in_any_rect(const struct macrdna_display_rect_wire *r, uint32_t n, uint32_t x, uint32_t y)
{
	for (uint32_t i = 0; i < n; i++)
		if (x >= r[i].x && x < r[i].x + r[i].width && y >= r[i].y && y < r[i].y + r[i].height)
			return true;
	return false;
}

/* Every byte of the surface mapping must match the model; padding stays sentinel. */
static void verify_surface(const struct macrdna_disp_surface &s,
			   const struct macrdna_display_rect_wire *clipped, uint32_t n, bool full)
{
	const uint8_t *base = static_cast<const uint8_t *>(s.cpu_ptr);
	for (uint32_t y = 0; y < kH; y++) {
		const uint32_t *row = reinterpret_cast<const uint32_t *>(base + static_cast<size_t>(y) * s.stride);
		for (uint32_t x = 0; x < kW; x++) {
			const bool written = full || in_any_rect(clipped, n, x, y);
			const uint32_t want = written ? expected_pixel(x, y) : kSentinel;
			if (row[x] != want) {
				std::fprintf(stderr, "pixel mismatch at (%u,%u): got %08x want %08x\n", x, y,
					     row[x], want);
				std::abort();
			}
		}
		for (uint32_t x = kW; x < s.stride / 4u; x++)
			CHECK(row[x] == kSentinel); /* row padding is never touched */
	}
	const uint32_t *tail = reinterpret_cast<const uint32_t *>(base + static_cast<size_t>(kH) * s.stride);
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
	CHECK(macrdna_display_blit_target_create(mctx, surf.cpu_ptr, static_cast<size_t>(surf.size), kW, kH,
						 surf.stride, backing_free, &fc, &tgt) == 0);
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
	CHECK(macrdna_disp_client_present(h.cli, surf.surface_id, clipped, 3, nullptr, 0, 42, &stats) == 0);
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
	CHECK(macrdna_display_blit_target_create(mctx, surf.cpu_ptr, static_cast<size_t>(surf.size), kW, kH,
						 kW * 4u + 4u, backing_free, &fc, &bad) == -EINVAL);
	CHECK(bad == nullptr);
	CHECK(macrdna_display_blit_target_create(mctx, static_cast<uint8_t *>(surf.cpu_ptr) + 4096,
						 static_cast<size_t>(surf.size) - 16384u, kW, 100, surf.stride,
						 backing_free, &fc, &bad) == -EINVAL);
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

int main(void)
{
	test_client_round_trip();
	test_metal_dirty_rect_blit();
	std::printf("ALL MACRDNA DISPLAY AGENT SUITES PASSED (2/2)\n");
	return 0;
}
