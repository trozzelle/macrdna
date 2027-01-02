/*
 * macrdna display agent: macrdna_display_agent.mm
 *
 * Opt-in desktop mirroring agent. A CGVirtualDisplay matching the lit
 * connector's EDID modes is captured with ScreenCaptureKit; every frame's
 * dirty rects are blitted by Metal straight into DART slab-backed staging
 * surfaces (zero-copy MTLBuffer wrap) and presented to macrdnad over Wire v2.
 *
 * Manual retain/release (-fno-objc-arc). The Metal dirty-rect blit helper and
 * the pure bookkeeping around it (dirty-rect clipping, the staging ring, the
 * mirrored refresh rate) are always compiled; the daemon (SCStream, virtual
 * display, main) is compiled unless MACRDNA_DISPLAY_AGENT_NO_MAIN is defined
 * so tests can link the rest directly.
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "macrdna_display_blit.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <new>

/* ------------------------------------------------------------------------- */
/* Dirty-rect geometry                                                        */
/* ------------------------------------------------------------------------- */

namespace
{

constexpr uint32_t kPixelFormatBGRA = 0x42475241u; /* kCVPixelFormatType_32BGRA */

using Box = macrdna_display_box;

} /* namespace */

bool macrdna_display_box_clip(const struct macrdna_display_rect_wire *rect, uint32_t width,
                              uint32_t height, struct macrdna_display_box *out)
{
	const uint64_t x1 = std::min<uint64_t>(static_cast<uint64_t>(rect->x) + rect->width, width);
	const uint64_t y1 =
		std::min<uint64_t>(static_cast<uint64_t>(rect->y) + rect->height, height);
	if (rect->x >= x1 || rect->y >= y1)
		return false;
	*out = Box{rect->x, rect->y, static_cast<uint32_t>(x1), static_cast<uint32_t>(y1)};
	return true;
}

bool macrdna_display_box_clip_f(double x, double y, double w, double h, uint32_t width,
                                uint32_t height, struct macrdna_display_box *out)
{
	const double x0 = std::max(0.0, std::floor(x));
	const double y0 = std::max(0.0, std::floor(y));
	const double x1 = std::min<double>(width, std::ceil(x + w));
	const double y1 = std::min<double>(height, std::ceil(y + h));
	if (!(x1 > x0) || !(y1 > y0))
		return false;
	*out = Box{static_cast<uint32_t>(x0), static_cast<uint32_t>(y0), static_cast<uint32_t>(x1),
	           static_cast<uint32_t>(y1)};
	return true;
}

struct macrdna_display_box macrdna_display_box_union(struct macrdna_display_box a,
                                                     struct macrdna_display_box b)
{
	return Box{std::min(a.x0, b.x0), std::min(a.y0, b.y0), std::max(a.x1, b.x1),
	           std::max(a.y1, b.y1)};
}

struct macrdna_display_rect_wire macrdna_display_box_rect(struct macrdna_display_box box)
{
	struct macrdna_display_rect_wire r = {box.x0, box.y0, box.x1 - box.x0, box.y1 - box.y0};
	return r;
}

void macrdna_display_damage_init(struct macrdna_display_damage *damage)
{
	damage->count = 0u;
	damage->bbox = Box{};
}

void macrdna_display_damage_add(struct macrdna_display_damage *damage,
                                struct macrdna_display_box box)
{
	damage->bbox = damage->count == 0u ? box : macrdna_display_box_union(damage->bbox, box);
	if (damage->count < MACRDNA_DISPLAY_MAX_RECTS)
		damage->box[damage->count] = box;
	if (damage->count != UINT32_MAX)
		damage->count++;
}

uint32_t macrdna_display_damage_rects(const struct macrdna_display_damage *damage,
                                      struct macrdna_display_rect_wire *out)
{
	if (damage->count == 0u)
		return 0u;
	if (damage->count > MACRDNA_DISPLAY_MAX_RECTS) {
		out[0] = macrdna_display_box_rect(damage->bbox);
		return 1u;
	}
	for (uint32_t i = 0; i < damage->count; i++)
		out[i] = macrdna_display_box_rect(damage->box[i]);
	return damage->count;
}

/* ------------------------------------------------------------------------- */
/* Staging ring                                                               */
/* ------------------------------------------------------------------------- */

namespace
{

/* The daemon may still read the frame this surface was last presented with. */
bool ring_slot_busy(const struct macrdna_display_ring &ring,
                    const struct macrdna_display_ring_slot &s)
{
	return s.in_flight && !s.replaced && ring.flipped < s.flip_rank;
}

/* Counters that moved backwards, or that finished more frames than arrived, do not describe one pipeline. */
bool ring_counters_valid(const struct macrdna_display_ring &ring,
                         const struct macrdna_display_stats_wire &st)
{
	if (st.frames_flipped > st.frames_received ||
	    st.frames_replaced > st.frames_received - st.frames_flipped)
		return false;
	return !ring.have_stats ||
	       (st.frames_received >= ring.received && st.frames_flipped >= ring.flipped &&
	        st.frames_replaced >= ring.replaced);
}

void ring_take_counters(struct macrdna_display_ring *ring,
                        const struct macrdna_display_stats_wire &st)
{
	ring->received = st.frames_received;
	ring->flipped = st.frames_flipped;
	ring->replaced = st.frames_replaced;
	ring->have_stats = true;
}

} /* namespace */

void macrdna_display_ring_init(struct macrdna_display_ring *ring, uint32_t nslots)
{
	std::memset(ring, 0, sizeof(*ring));
	ring->nslots = std::clamp<uint32_t>(nslots, 1u, MACRDNA_DISPLAY_RING_MAX);
	ring->last = -1;
	for (struct macrdna_display_ring_slot &s : ring->slot)
		s.stale = true;
}

void macrdna_display_ring_add_damage(struct macrdna_display_ring *ring,
                                     struct macrdna_display_box frame)
{
	for (uint32_t i = 0; i < ring->nslots; i++) {
		struct macrdna_display_ring_slot &s = ring->slot[i];
		if (s.stale)
			continue;
		s.acc = s.has_acc ? macrdna_display_box_union(s.acc, frame) : frame;
		s.has_acc = true;
	}
}

bool macrdna_display_ring_acquire(struct macrdna_display_ring *ring, uint32_t *slot)
{
	for (uint32_t i = 0; i < ring->nslots; i++) {
		const uint32_t idx = (ring->next + i) % ring->nslots;
		if (ring_slot_busy(*ring, ring->slot[idx]))
			continue;
		*slot = idx;
		ring->next = (idx + 1u) % ring->nslots;
		return true;
	}
	return false;
}

bool macrdna_display_ring_region(const struct macrdna_display_ring *ring, uint32_t slot,
                                 struct macrdna_display_box *out)
{
	const struct macrdna_display_ring_slot &s = ring->slot[slot];
	if (s.stale || !s.has_acc)
		return false;
	*out = s.acc;
	return true;
}

void macrdna_display_ring_written(struct macrdna_display_ring *ring, uint32_t slot)
{
	ring->slot[slot].stale = false;
	ring->slot[slot].has_acc = false;
}

void macrdna_display_ring_invalidate(struct macrdna_display_ring *ring)
{
	for (uint32_t i = 0; i < ring->nslots; i++) {
		ring->slot[i].stale = true;
		ring->slot[i].has_acc = false;
	}
}

bool macrdna_display_ring_presented(struct macrdna_display_ring *ring, uint32_t slot,
                                    const struct macrdna_display_stats_wire *st)
{
	/* The frame just accepted sits in the mailbox, so it cannot count as replaced yet. */
	if (!ring_counters_valid(*ring, *st) || st->frames_replaced >= st->frames_received)
		return false;

	/*
	 * This client is the only presenter, so a present that replaced a frame replaced
	 * the one before it, still waiting in the mailbox. If other presents slipped in
	 * (received advanced by more than one) the replaced frame is unknown: leave the
	 * previous surface to the flip counter instead.
	 */
	if (ring->have_stats && ring->last >= 0 && st->frames_received == ring->received + 1u &&
	    st->frames_replaced == ring->replaced + 1u)
		ring->slot[ring->last].replaced = true;

	struct macrdna_display_ring_slot &s = ring->slot[slot];
	s.in_flight = true;
	s.replaced = false;
	s.flip_rank = st->frames_received - st->frames_replaced;
	ring->last = static_cast<int32_t>(slot);
	ring_take_counters(ring, *st);
	return true;
}

bool macrdna_display_ring_observe(struct macrdna_display_ring *ring,
                                  const struct macrdna_display_stats_wire *st)
{
	if (!ring_counters_valid(*ring, *st))
		return false;
	ring_take_counters(ring, *st);
	return true;
}

/* ------------------------------------------------------------------------- */
/* Mirrored mode                                                              */
/* ------------------------------------------------------------------------- */

uint32_t macrdna_display_resolve_refresh_mhz(uint32_t lit_refresh,
                                             const struct macrdna_display_modes_wire *modes,
                                             uint32_t width, uint32_t height)
{
	uint32_t mhz = 0u;
	if (lit_refresh != 0u) {
		mhz = lit_refresh > 1000u ? lit_refresh : lit_refresh * 1000u;
	} else if (modes) {
		const uint32_t n = std::min<uint32_t>(modes->count, MACRDNA_DISPLAY_MODES_MAX);
		for (uint32_t i = 0; i < n; i++) {
			const struct macrdna_display_mode_wire &m = modes->mode[i];
			if ((m.flags & MACRDNA_DISPLAY_MODE_INTERLACE) || m.width != width ||
			    m.height != height || m.refresh_mhz == 0u)
				continue;
			if (mhz == 0u || (m.flags & MACRDNA_DISPLAY_MODE_PREFERRED))
				mhz = m.refresh_mhz;
			if (m.flags & MACRDNA_DISPLAY_MODE_PREFERRED)
				break;
		}
	}
	if (mhz == 0u)
		mhz = 60000u;
	return std::clamp<uint32_t>(mhz, 1000u, 1000000u);
}

/* ------------------------------------------------------------------------- */
/* Metal dirty-rect IOSurface -> slab blit                                    */
/* ------------------------------------------------------------------------- */

struct macrdna_display_blit_target {
	macrdna_metal_buf_t *buf;
	id<MTLTexture> tex;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	macrdna_metal_backing_free_fn user_free;
	void *user_ctx;
	bool armed;
};

static void blit_target_backing_free(void *ctx, void *cpu_ptr, size_t size)
{
	auto *t = static_cast<macrdna_display_blit_target *>(ctx);
	if (t->armed && t->user_free)
		t->user_free(t->user_ctx, cpu_ptr, size);
}

int macrdna_display_blit_target_create(macrdna_metal_ctx_t *ctx, void *cpu_ptr, size_t size,
                                       uint32_t width, uint32_t height, uint32_t stride,
                                       macrdna_metal_backing_free_fn backing_free,
                                       void *backing_ctx, macrdna_display_blit_target_t **out)
{
	if (!out)
		return -EINVAL;
	*out = nullptr;
	if (!ctx || !cpu_ptr || width == 0u || height == 0u ||
	    static_cast<uint64_t>(stride) < static_cast<uint64_t>(width) * 4u ||
	    static_cast<uint64_t>(stride) * height > size)
		return -EINVAL;

	id<MTLDevice> dev = (id<MTLDevice>)macrdna_metal_ctx_mtl_device(ctx);
	if (dev == nil)
		return -EINVAL;
	const NSUInteger align =
		[dev minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatBGRA8Unorm];
	if (align != 0u && (stride % align) != 0u)
		return -EINVAL;

	auto *t = new (std::nothrow) macrdna_display_blit_target();
	if (!t)
		return -ENOMEM;
	t->width = width;
	t->height = height;
	t->stride = stride;
	t->user_free = backing_free;
	t->user_ctx = backing_ctx;
	t->armed = false;

	int rc = macrdna_metal_buf_wrap(ctx, cpu_ptr, 0u, size, MACRDNA_METAL_FLAG_ZERO_COPY_ONLY,
	                                blit_target_backing_free, t, &t->buf);
	if (rc != 0) {
		delete t;
		return rc;
	}

	struct macrdna_metal_buf_info info;
	rc = macrdna_metal_buf_get_info(t->buf, &info);
	if (rc == 0) {
		@autoreleasepool {
			MTLTextureDescriptor *desc = [MTLTextureDescriptor
				texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
							     width:width
							    height:height
							 mipmapped:NO];
			desc.storageMode = MTLStorageModeShared;
			desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
			t->tex = [(id<MTLBuffer>)info.mtl_buffer newTextureWithDescriptor:desc
										   offset:0
									      bytesPerRow:stride];
		}
		if (t->tex == nil)
			rc = -EXDEV;
	}
	if (rc != 0) {
		/* Ownership of the backing stays with the caller on failure. */
		(void)macrdna_metal_buf_destroy(t->buf);
		delete t;
		return rc;
	}

	t->armed = true;
	*out = t;
	return 0;
}

int macrdna_display_blit_target_destroy(macrdna_display_blit_target_t *t)
{
	if (!t)
		return 0;
	@autoreleasepool {
		[t->tex release];
		t->tex = nil;
	}
	int rc = macrdna_metal_buf_destroy(t->buf);
	if (rc != 0)
		return rc; /* still referenced: target stays valid for the caller to retry */
	delete t;
	return 0;
}

int macrdna_display_blit_dirty_rects(macrdna_metal_ctx_t *ctx, macrdna_display_blit_target_t *t,
                                     IOSurfaceRef src,
                                     const struct macrdna_display_rect_wire *rects,
                                     uint32_t rect_count)
{
	if (!ctx || !t || !src || (rect_count > 0u && !rects))
		return -EINVAL;
	if (IOSurfaceGetPixelFormat(src) != kPixelFormatBGRA)
		return -EINVAL;

	const uint32_t cw =
		std::min<uint32_t>(static_cast<uint32_t>(IOSurfaceGetWidth(src)), t->width);
	const uint32_t ch =
		std::min<uint32_t>(static_cast<uint32_t>(IOSurfaceGetHeight(src)), t->height);
	if (cw == 0u || ch == 0u)
		return -EINVAL;

	/* Clip every rect to the overlap of both surfaces and drop empty ones. */
	const uint32_t n = rect_count == 0u ? 1u : rect_count;
	Box *boxes = new (std::nothrow) Box[n];
	if (!boxes)
		return -ENOMEM;
	uint32_t nbox = 0u;
	uint32_t row_min = ch, row_max = 0u;
	if (rect_count == 0u) {
		boxes[nbox++] = Box{0u, 0u, cw, ch};
	} else {
		for (uint32_t i = 0; i < rect_count; i++) {
			Box b;
			if (macrdna_display_box_clip(&rects[i], cw, ch, &b))
				boxes[nbox++] = b;
		}
	}
	if (nbox == 0u) {
		delete[] boxes;
		return 0;
	}
	for (uint32_t i = 0; i < nbox; i++) {
		row_min = std::min(row_min, boxes[i].y0);
		row_max = std::max(row_max, boxes[i].y1);
	}

	int rc = 0;
	@autoreleasepool {
		id<MTLDevice> dev = (id<MTLDevice>)macrdna_metal_ctx_mtl_device(ctx);
		id<MTLCommandQueue> q = (id<MTLCommandQueue>)macrdna_metal_ctx_mtl_queue(ctx);

		MTLTextureDescriptor *desc = [MTLTextureDescriptor
			texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
						     width:IOSurfaceGetWidth(src)
						    height:IOSurfaceGetHeight(src)
						 mipmapped:NO];
		desc.storageMode = MTLStorageModeShared;
		desc.usage = MTLTextureUsageShaderRead;
		id<MTLTexture> src_tex = [dev newTextureWithDescriptor:desc iosurface:src plane:0];
		if (src_tex == nil) {
			rc = -EINVAL;
		} else {
			id<MTLCommandBuffer> cb = [q commandBuffer];
			id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
			if (cb == nil || blit == nil) {
				rc = -EIO; /* the queue handed out nothing to encode into */
			} else {
				for (uint32_t i = 0; i < nbox; i++) {
					const Box &b = boxes[i];
					[blit copyFromTexture:src_tex
						      sourceSlice:0
						      sourceLevel:0
						     sourceOrigin:MTLOriginMake(b.x0, b.y0, 0)
						       sourceSize:MTLSizeMake(b.x1 - b.x0,
					                                      b.y1 - b.y0, 1)
							toTexture:t->tex
						 destinationSlice:0
						 destinationLevel:0
						destinationOrigin:MTLOriginMake(b.x0, b.y0, 0)];
				}
				[blit endEncoding];
				[cb commit];
				[cb waitUntilCompleted];
				if ([cb status] != MTLCommandBufferStatusCompleted)
					rc = -EIO;
			}
			[src_tex release];
		}
	}
	delete[] boxes;
	if (rc != 0)
		return rc;

	const size_t off = static_cast<size_t>(row_min) * t->stride;
	const size_t end = static_cast<size_t>(row_max) * t->stride;
	return macrdna_metal_buf_sync_to_r9700(t->buf, off, end - off);
}

#ifndef MACRDNA_DISPLAY_AGENT_NO_MAIN

#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#import "CGVirtualDisplayPrivate.h"

#include "macrdna_display_client.h"

#include <atomic>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace
{

constexpr uint32_t kRingSlots = 3u;

/*
 * A frame waits at most this long for the daemon to finish with a staging
 * surface, polling its counters every kSlotPollNs; past that the pipeline is
 * stuck and the session is rebuilt.
 */
constexpr uint64_t kSlotWaitNs = 500ull * 1000000ull;
constexpr uint64_t kSlotPollNs = 1ull * 1000000ull;

/* Delay between session build attempts: doubled after each failure up to the cap. */
constexpr uint32_t kRetryMinMs = 2000u;
constexpr uint32_t kRetryMaxMs = 30000u;

volatile sig_atomic_t g_stop = 0;

void on_signal(int)
{
	g_stop = 1;
}

uint64_t now_ns()
{
	return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

void sleep_ns(uint64_t ns)
{
	struct timespec ts;
	ts.tv_sec = static_cast<time_t>(ns / 1000000000ull);
	ts.tv_nsec = static_cast<long>(ns % 1000000000ull);
	nanosleep(&ts, nullptr);
}

void agent_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void agent_log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	std::fputs("macrdna-display-agent: ", stderr);
	std::vfprintf(stderr, fmt, ap);
	std::fputc('\n', stderr);
	va_end(ap);
}

const char *wire_err(int32_t rc, char *buf, size_t cap)
{
	return macrdna_wire_strerror(rc, buf, cap);
}

struct Options {
	const char *socket_path = nullptr;
	std::string connector = "auto";
	uint32_t poll_ms = 250u;
};

void print_usage(FILE *f)
{
	std::fprintf(f,
	             "Usage: macrdna-display-agent [options]\n"
	             "\n"
	             "Mirrors a CGVirtualDisplay to a macrdnad connector through DART slab\n"
	             "staging surfaces (Metal dirty-rect blit, zero-copy).\n"
	             "\n"
	             "Options:\n"
	             "  --socket PATH       Daemon Unix socket (default: $MACRDNA_SOCKET)\n"
	             "  --connector NAME    Connector to mirror to, or \"auto\" (default)\n"
	             "  --poll-ms MS        Hotplug poll interval in milliseconds (default 250)\n"
	             "  -h, --help          Show this help\n");
}

/* One staging surface of the ring. */
struct Agent;

struct Slot {
	Agent *agent = nullptr;
	struct macrdna_disp_surface surf = {};
	macrdna_display_blit_target_t *blit = nullptr;
};

struct Agent {
	Options opt;
	macrdna_metal_ctx_t *mtl = nullptr;
	macrdna_disp_client_t *cli = nullptr;

	/* Set by the main thread, polled by the frame queue. */
	std::atomic<bool> active{false};
	bool output_on = false;
	char connector[MACRDNA_SCANOUT_NAME_BYTES] = {0};
	uint32_t width = 0, height = 0, refresh_mhz = 0;
	uint32_t session_epoch = 0;

	Slot slots[kRingSlots];
	/* damage each slot owes, daemon in-flight tracking */
	struct macrdna_display_ring ring = {};
	bool need_full_present = true;
	uint64_t presents = 0;

	CGVirtualDisplay *vdisp = nil;
	dispatch_queue_t frame_queue = nullptr;
	dispatch_queue_t vd_queue = nullptr;
	SCStream *stream = nil;
	id output = nil;
	bool output_added = false;   /* addStreamOutput succeeded */
	bool stream_started = false; /* startCapture was issued: stop it on teardown */

	/* Set by the frame queue and the main thread. */
	std::atomic<bool> fatal{false};
	/*
	 * Set by callbacks that can run after teardown (the virtual display's
	 * termination handler, the stream delegate). Every session gets a fresh
	 * flag; the callbacks keep their own reference and never touch the Agent,
	 * so a late one can neither fail the next session nor outlive the Agent.
	 */
	std::shared_ptr<std::atomic<bool>> session_dead;
};

bool session_failed(const Agent *a)
{
	return a->fatal.load() || (a->session_dead && a->session_dead->load());
}

void slot_backing_free(void *ctx, void * /*cpu_ptr*/, size_t /*size*/)
{
	auto *s = static_cast<Slot *>(ctx);
	(void)macrdna_disp_client_surface_free(s->agent->cli, &s->surf);
}

/* ---- dirty rect handling ---- */

/* SCStreamFrameInfoDirtyRects entries are CGRect dictionaries (or NSValues). */
uint32_t parse_dirty_rects(NSArray *arr, uint32_t fw, uint32_t fh,
                           struct macrdna_display_rect_wire *out, Box *bbox)
{
	struct macrdna_display_damage damage;
	macrdna_display_damage_init(&damage);
	for (id e in arr) {
		CGRect r = CGRectZero;
		bool ok = false;
		if ([e isKindOfClass:[NSDictionary class]])
			ok = CGRectMakeWithDictionaryRepresentation((CFDictionaryRef)e, &r);
		else if ([e isKindOfClass:[NSValue class]]) {
			r = [(NSValue *)e rectValue];
			ok = true;
		}
		Box b;
		if (ok && macrdna_display_box_clip_f(r.origin.x, r.origin.y, r.size.width,
		                                     r.size.height, fw, fh, &b))
			macrdna_display_damage_add(&damage, b);
	}
	if (damage.count == 0u)
		return 0u;
	*bbox = damage.bbox;
	return macrdna_display_damage_rects(&damage, out);
}

/* ---- frame pipeline (runs on frame_queue) ---- */

bool transient_wire_error(int32_t rc)
{
	return rc == -MACRDNA_LX_EBUSY || rc == -MACRDNA_LX_EAGAIN;
}

/* One MACRDNA_DISP_STATS round trip; the caller judges a failure, so nothing is logged here. */
int32_t poll_stats(Agent *a, struct macrdna_display_stats_wire *out)
{
	struct macrdna_display_ctrl_req req;
	std::memset(&req, 0, sizeof(req));
	req.subop = MACRDNA_DISP_STATS;
	struct macrdna_display_ctrl_resp resp;
	const int32_t rc = macrdna_disp_client_ctrl(a->cli, &req, &resp);
	if (rc == 0)
		*out = resp.u.stats;
	return rc;
}

/*
 * Pick a staging surface the daemon is finished with. A saturated daemon can
 * still hold every surface in its copy/flip queue; polling its counters until
 * one frees up beats overwriting pixels the copy engine is reading. Waiting
 * instead of dropping the frame also means the last frame before the screen
 * goes idle is never lost. False when the session is ending or must be rebuilt.
 */
bool acquire_slot(Agent *a, uint32_t *slot)
{
	if (macrdna_display_ring_acquire(&a->ring, slot))
		return true;

	const uint64_t deadline = now_ns() + kSlotWaitNs;
	for (;;) {
		if (!a->active.load(std::memory_order_acquire) || session_failed(a) || g_stop)
			return false;

		struct macrdna_display_stats_wire st;
		const int32_t rc = poll_stats(a, &st);
		if (rc == 0) {
			if (!macrdna_display_ring_observe(&a->ring, &st)) {
				agent_log("daemon display counters are inconsistent; rebuilding");
				a->fatal.store(true);
				return false;
			}
			if (st.error != 0) {
				agent_log("daemon display worker stopped (%d); rebuilding",
				          st.error);
				a->fatal.store(true);
				return false;
			}
			if (macrdna_display_ring_acquire(&a->ring, slot))
				return true;
		} else if (!transient_wire_error(rc)) {
			char eb[96];
			agent_log("display stats failed: %s", wire_err(rc, eb, sizeof(eb)));
			a->fatal.store(true);
			return false;
		}
		if (now_ns() >= deadline) {
			agent_log("daemon still reads every staging surface; rebuilding");
			a->fatal.store(true);
			return false;
		}
		sleep_ns(kSlotPollNs);
	}
}

void agent_on_frame(Agent *a, IOSurfaceRef io, NSArray *dirty)
{
	if (!a->active.load(std::memory_order_acquire) || session_failed(a))
		return;
	if (IOSurfaceGetWidth(io) != a->width || IOSurfaceGetHeight(io) != a->height)
		return;

	const Box full = {0u, 0u, a->width, a->height};
	struct macrdna_display_rect_wire present_rects[MACRDNA_DISPLAY_MAX_RECTS];
	uint32_t present_count = 0u;
	Box bbox = full;
	if (dirty != nil)
		present_count = parse_dirty_rects(dirty, a->width, a->height, present_rects, &bbox);
	if (present_count == 0u) {
		if (dirty != nil && [dirty count] == 0u && !a->need_full_present)
			return; /* nothing changed */
		bbox = full;
		present_rects[0] = macrdna_display_box_rect(full);
		present_count = 1u;
	}
	if (a->need_full_present) {
		bbox = full;
		present_rects[0] = macrdna_display_box_rect(full);
		present_count = 1u;
	}

	/* Every slot lags behind by the damage of frames it did not receive. */
	macrdna_display_ring_add_damage(&a->ring, bbox);

	uint32_t idx = 0u;
	if (!acquire_slot(a, &idx))
		return;
	Slot &slot = a->slots[idx];

	int rc;
	struct macrdna_display_box owed;
	if (macrdna_display_ring_region(&a->ring, idx, &owed)) {
		struct macrdna_display_rect_wire r = macrdna_display_box_rect(owed);
		rc = macrdna_display_blit_dirty_rects(a->mtl, slot.blit, io, &r, 1u);
	} else {
		rc = macrdna_display_blit_dirty_rects(a->mtl, slot.blit, io, nullptr, 0u);
	}
	if (rc != 0) {
		agent_log("blit failed (%d)", rc);
		macrdna_display_ring_invalidate(&a->ring);
		a->need_full_present = true;
		return;
	}
	macrdna_display_ring_written(&a->ring, idx);

	struct macrdna_display_stats_wire stats;
	int32_t prc = macrdna_disp_client_present(a->cli, slot.surf.surface_id, present_rects,
	                                          present_count, nullptr, 0u, now_ns(), &stats);
	if (prc != 0) {
		char eb[96];
		agent_log("present failed: %s", wire_err(prc, eb, sizeof(eb)));
		a->need_full_present = true;
		if (macrdna_disp_client_is_gone(a->cli) || !transient_wire_error(prc))
			a->fatal.store(true);
		return;
	}
	if (!macrdna_display_ring_presented(&a->ring, idx, &stats)) {
		agent_log("daemon display counters are inconsistent; rebuilding");
		a->fatal.store(true);
		return;
	}
	a->need_full_present = false;
	a->presents++;
}

} /* namespace */

@interface MacrdnaStreamOutput : NSObject <SCStreamOutput, SCStreamDelegate>
- (instancetype)initWithAgent:(Agent *)agent dead:(std::shared_ptr<std::atomic<bool>>)dead;
/* Late stream callbacks become no-ops. Teardown calls this first, then drains the frame queue. */
- (void)invalidate;
@end

@implementation MacrdnaStreamOutput {
	std::atomic<Agent *> _agent;
	std::shared_ptr<std::atomic<bool>> _dead;
}

- (instancetype)initWithAgent:(Agent *)agent dead:(std::shared_ptr<std::atomic<bool>>)dead
{
	self = [super init];
	if (self) {
		_agent.store(agent, std::memory_order_release);
		_dead = std::move(dead);
	}
	return self;
}

- (void)invalidate
{
	_agent.store(nullptr, std::memory_order_release);
}

- (void)stream:(SCStream *)stream
	didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
		       ofType:(SCStreamOutputType)type
{
	(void)stream;
	Agent *agent = _agent.load(std::memory_order_acquire);
	if (agent == nullptr || type != SCStreamOutputTypeScreen ||
	    !CMSampleBufferIsValid(sampleBuffer))
		return;
	@autoreleasepool {
		CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, false);
		if (!atts || CFArrayGetCount(atts) == 0)
			return;
		NSDictionary *info = (NSDictionary *)CFArrayGetValueAtIndex(atts, 0);
		NSNumber *status = info[SCStreamFrameInfoStatus];
		if (status == nil || [status integerValue] != SCFrameStatusComplete)
			return;
		CVImageBufferRef pb = CMSampleBufferGetImageBuffer(sampleBuffer);
		IOSurfaceRef io = pb ? CVPixelBufferGetIOSurface(pb) : nullptr;
		if (!io)
			return;
		agent_on_frame(agent, io, info[SCStreamFrameInfoDirtyRects]);
	}
}

- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error
{
	(void)stream;
	if (_agent.load(std::memory_order_acquire) == nullptr)
		return; /* stopped by session teardown */
	const char *msg = error ? [[error localizedDescription] UTF8String] : nullptr;
	agent_log("capture stopped: %s", msg ? msg : "unknown error");
	_dead->store(true, std::memory_order_release);
}

@end

namespace
{

/* ---- connector probing ---- */

bool ctrl(Agent *a, uint32_t subop, const char *connector, uint32_t w, uint32_t h, uint32_t mhz,
          struct macrdna_display_ctrl_resp *resp, const char *what)
{
	struct macrdna_display_ctrl_req req;
	std::memset(&req, 0, sizeof(req));
	req.subop = subop;
	req.width = w;
	req.height = h;
	req.refresh_mhz = mhz;
	if (connector)
		std::snprintf(req.connector, sizeof(req.connector), "%s", connector);
	int32_t rc = macrdna_disp_client_ctrl(a->cli, &req, resp);
	if (rc != 0) {
		char eb[96];
		agent_log("%s failed: %s", what, wire_err(rc, eb, sizeof(eb)));
		return false;
	}
	return true;
}

const macrdna_display_connector_wire *pick_connector(const struct macrdna_display_report_wire &r,
                                                     const std::string &want)
{
	const uint32_t n = std::min<uint32_t>(r.connectors, MACRDNA_DISPLAY_CONNECTORS_MAX);
	const bool any = want.empty() || want == "auto";
	for (uint32_t i = 0; i < n; i++) {
		const auto &c = r.connector[i];
		if (c.status != 1u)
			continue;
		if (any || want == c.name)
			return &c;
	}
	return nullptr;
}

/* The session's connector is still connected and lit at the size the session was built for. */
bool mirror_output_intact(const struct macrdna_display_report_wire &r, const Agent *a)
{
	const uint32_t n = std::min<uint32_t>(r.connectors, MACRDNA_DISPLAY_CONNECTORS_MAX);
	for (uint32_t i = 0; i < n; i++) {
		const auto &c = r.connector[i];
		if (std::strncmp(c.name, a->connector, sizeof(a->connector)) != 0)
			continue;
		return c.status == 1u && c.lit != 0u && c.lit_width == a->width &&
		       c.lit_height == a->height;
	}
	return false;
}

/* ---- ScreenCaptureKit / virtual display ---- */

/*
 * One SCShareableContent request. Its completion handler can run after the wait
 * gave up, so the outcome lives here, shared by both sides, and the handler
 * keeps the content only while somebody is still waiting for it.
 */
struct ShareableRequest {
	std::mutex lock;
	dispatch_semaphore_t sem = dispatch_semaphore_create(0);
	bool abandoned = false; /* the waiter timed out */
	bool delivered = false;
	SCShareableContent *content = nil; /* retained while held here */
	std::string error;                 /* why no content arrived */

	~ShareableRequest()
	{
		[content release];
		dispatch_release(sem);
	}
};

SCDisplay *wait_for_scdisplay(CGDirectDisplayID did)
{
	for (int attempt = 0; attempt < 50 && !g_stop; attempt++) {
		auto req = std::make_shared<ShareableRequest>();
		[SCShareableContent getShareableContentWithCompletionHandler:^(
					    SCShareableContent *c, NSError *e) {
		  std::lock_guard<std::mutex> hold(req->lock);
		  if (req->abandoned)
			  return; /* nobody is waiting any more: keep nothing */
		  req->content = [c retain];
		  if (c == nil) {
			  const char *msg = e ? [[e localizedDescription] UTF8String] : nullptr;
			  req->error = msg ? msg : "unknown error";
		  }
		  req->delivered = true;
		  dispatch_semaphore_signal(req->sem);
		}];
		(void)dispatch_semaphore_wait(req->sem,
		                              dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));

		SCShareableContent *content = nil;
		std::string error;
		bool delivered;
		{
			std::lock_guard<std::mutex> hold(req->lock);
			delivered = req->delivered;
			if (!delivered)
				req->abandoned =
					true; /* a late handler must not retain the content */
			content = req->content;
			req->content = nil; /* ownership moves to this frame */
			error = req->error;
		}
		if (!delivered) {
			agent_log("shareable content request timed out");
			return nil;
		}
		if (content == nil) {
			/* Typically missing Screen Recording permission: asking again will not change the answer. */
			agent_log("shareable content unavailable: %s (grant Screen Recording "
			          "permission)",
			          error.c_str());
			return nil;
		}
		SCDisplay *found = nil;
		for (SCDisplay *d in content.displays) {
			if (d.displayID == did) {
				found = [d retain];
				break;
			}
		}
		[content release];
		if (found)
			return [found autorelease];
		[NSThread sleepForTimeInterval:0.1];
	}
	return nil;
}

bool create_virtual_display(Agent *a, const struct macrdna_display_modes_wire &modes,
                            const char *name, uint32_t width_mm, uint32_t height_mm,
                            uint32_t connector_id)
{
	Class dcls = NSClassFromString(@"CGVirtualDisplayDescriptor");
	Class mcls = NSClassFromString(@"CGVirtualDisplayMode");
	Class scls = NSClassFromString(@"CGVirtualDisplaySettings");
	Class vcls = NSClassFromString(@"CGVirtualDisplay");
	if (!dcls || !mcls || !scls || !vcls) {
		agent_log("CGVirtualDisplay is unavailable on this macOS");
		return false;
	}

	/* The lit mode first so the virtual display comes up at the scanout size. */
	struct M {
		uint32_t w, h;
		double hz;
	};
	std::vector<M> list;
	list.push_back(M{a->width, a->height, a->refresh_mhz / 1000.0});
	const uint32_t n = std::min<uint32_t>(modes.count, MACRDNA_DISPLAY_MODES_MAX);
	for (uint32_t i = 0; i < n; i++) {
		const auto &m = modes.mode[i];
		if ((m.flags & MACRDNA_DISPLAY_MODE_INTERLACE) || m.width == 0u || m.height == 0u ||
		    m.refresh_mhz == 0u)
			continue;
		bool dup = false;
		for (const M &e : list)
			if (e.w == m.width && e.h == m.height &&
			    static_cast<uint32_t>(e.hz * 1000.0 + 0.5) == m.refresh_mhz)
				dup = true;
		if (!dup)
			list.push_back(M{m.width, m.height, m.refresh_mhz / 1000.0});
	}
	uint32_t max_w = 0u, max_h = 0u;
	for (const M &e : list) {
		max_w = std::max(max_w, e.w);
		max_h = std::max(max_h, e.h);
	}

	if (width_mm == 0u || height_mm == 0u) {
		width_mm = static_cast<uint32_t>(a->width * 25.4 / 96.0);
		height_mm = static_cast<uint32_t>(a->height * 25.4 / 96.0);
	}

	a->vd_queue =
		dispatch_queue_create("macrdna.display-agent.vdisplay", DISPATCH_QUEUE_SERIAL);
	NSString *ns_name = [NSString stringWithUTF8String:name];
	if (ns_name == nil) /* a monitor name that is not valid UTF-8 */
		ns_name = [NSString stringWithFormat:@"macrdna %s", a->connector];
	std::shared_ptr<std::atomic<bool>> dead = a->session_dead;
	CGVirtualDisplayDescriptor *d = [[dcls alloc] init];
	d.name = ns_name;
	d.vendorID = 0x4D52u;
	d.productID = 0x0001u;
	d.serialNum = connector_id;
	d.sizeInMillimeters = CGSizeMake(width_mm, height_mm);
	d.maxPixelsWide = max_w;
	d.maxPixelsHigh = max_h;
	d.redPrimary = CGPointMake(0.640, 0.330);
	d.greenPrimary = CGPointMake(0.300, 0.600);
	d.bluePrimary = CGPointMake(0.150, 0.060);
	d.whitePoint = CGPointMake(0.3127, 0.3290);
	d.queue = a->vd_queue;
	d.terminationHandler = ^(id, id) {
	  agent_log("virtual display terminated");
	  dead->store(true, std::memory_order_release);
	};

	CGVirtualDisplay *vd = [[vcls alloc] initWithDescriptor:d];
	[d release];
	if (vd == nil) {
		agent_log("CGVirtualDisplay creation failed");
		return false;
	}

	NSMutableArray *marr = [NSMutableArray arrayWithCapacity:list.size()];
	for (const M &e : list) {
		CGVirtualDisplayMode *m = [[mcls alloc] initWithWidth:e.w
							       height:e.h
							  refreshRate:e.hz];
		[marr addObject:m];
		[m release];
	}
	CGVirtualDisplaySettings *s = [[scls alloc] init];
	s.modes = marr;
	s.hiDPI = 0;
	s.refreshDeadline = 0.004;
	const BOOL applied = [vd applySettings:s];
	[s release];
	if (!applied) {
		agent_log("applying virtual display modes failed");
		[vd release];
		return false;
	}
	a->vdisp = vd;
	agent_log("virtual display %u created (%ux%u@%.3fHz, %ux%u mm)", vd.displayID, a->width,
	          a->height, a->refresh_mhz / 1000.0, width_mm, height_mm);
	return true;
}

bool start_capture(Agent *a)
{
	SCDisplay *sd = wait_for_scdisplay(a->vdisp.displayID);
	if (sd == nil) {
		agent_log("virtual display is not visible to ScreenCaptureKit");
		return false;
	}

	SCContentFilter *filter = [[SCContentFilter alloc] initWithDisplay:sd excludingWindows:@[]];
	SCStreamConfiguration *cfg = [[SCStreamConfiguration alloc] init];
	cfg.width = a->width;
	cfg.height = a->height;
	cfg.pixelFormat = kCVPixelFormatType_32BGRA;
	cfg.queueDepth = kRingSlots;
	cfg.showsCursor = YES;
	cfg.scalesToFit = NO;
	cfg.colorSpaceName = kCGColorSpaceSRGB;
	cfg.minimumFrameInterval = CMTimeMake(1000, static_cast<int32_t>(a->refresh_mhz));

	a->frame_queue =
		dispatch_queue_create("macrdna.display-agent.frames", DISPATCH_QUEUE_SERIAL);
	a->output = [[MacrdnaStreamOutput alloc] initWithAgent:a dead:a->session_dead];
	a->stream = [[SCStream alloc] initWithFilter:filter configuration:cfg delegate:a->output];
	[filter release];
	[cfg release];

	NSError *err = nil;
	if (![a->stream addStreamOutput:a->output
				   type:SCStreamOutputTypeScreen
		     sampleHandlerQueue:a->frame_queue
				  error:&err]) {
		const char *msg = err ? [[err localizedDescription] UTF8String] : nullptr;
		agent_log("addStreamOutput failed: %s", msg ? msg : "unknown error");
		return false;
	}
	a->output_added = true;

	__block bool ok = false;
	dispatch_semaphore_t sem = dispatch_semaphore_create(0);
	a->stream_started =
		true; /* a start is in flight: teardown stops it even if it never reports back */
	[a->stream startCaptureWithCompletionHandler:^(NSError *e) {
	  if (e) {
		  const char *msg = [[e localizedDescription] UTF8String];
		  agent_log("startCapture failed: %s", msg ? msg : "unknown error");
	  }
	  ok = (e == nil);
	  dispatch_semaphore_signal(sem);
	}];
	const long timed_out =
		dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
	dispatch_release(sem);
	if (timed_out) {
		agent_log("startCapture timed out");
		return false;
	}
	if (!ok)
		a->stream_started = false; /* the start failed: nothing is running */
	return ok;
}

/* ---- session lifecycle ---- */

void session_teardown(Agent *a)
{
	@autoreleasepool {
		a->active.store(false, std::memory_order_release);
		/* Late stream callbacks must not reach the agent while it is torn down. */
		[a->output invalidate];
		if (a->stream != nil) {
			if (a->stream_started) {
				dispatch_semaphore_t sem = dispatch_semaphore_create(0);
				[a->stream stopCaptureWithCompletionHandler:^(NSError *) {
				  dispatch_semaphore_signal(sem);
				}];
				(void)dispatch_semaphore_wait(
					sem, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC));
				dispatch_release(sem);
				a->stream_started = false;
			}
			if (a->output_added) {
				NSError *err = nil;
				[a->stream removeStreamOutput:a->output
							 type:SCStreamOutputTypeScreen
							error:&err];
				a->output_added = false;
			}
			[a->stream release];
			a->stream = nil;
		}
		if (a->frame_queue) {
			/* Drain in-flight frame callbacks before the surfaces go away. */
			dispatch_sync(a->frame_queue, ^{});
			dispatch_release(a->frame_queue);
			a->frame_queue = nullptr;
		}
		[a->output release];
		a->output = nil;

		[a->vdisp release];
		a->vdisp = nil;
		if (a->vd_queue) {
			/* Let a termination handler that is already queued run before the queue goes. */
			dispatch_sync(a->vd_queue, ^{});
			dispatch_release(a->vd_queue);
			a->vd_queue = nullptr;
		}

		if (a->mtl)
			(void)macrdna_metal_queue_wait_idle(a->mtl);
		for (Slot &s : a->slots) {
			if (s.blit) {
				if (macrdna_display_blit_target_destroy(s.blit) == 0)
					s.blit = nullptr;
			} else if (s.surf.surface_id != 0u) {
				(void)macrdna_disp_client_surface_free(a->cli, &s.surf);
			}
		}
		macrdna_display_ring_init(&a->ring, kRingSlots);
		a->need_full_present = true;

		if (a->output_on && a->cli && !macrdna_disp_client_is_gone(a->cli)) {
			struct macrdna_display_ctrl_resp resp;
			(void)ctrl(a, MACRDNA_DISP_OUTPUT_OFF, "", 0, 0, 0, &resp, "output off");
		}
		a->output_on = false;
		/* Every callback that could still set these has been drained or holds its own flag. */
		a->session_dead.reset();
		a->fatal.store(false);
	}
}

bool session_build(Agent *a, const struct macrdna_display_report_wire &status)
{
	const auto *c = pick_connector(status, a->opt.connector);
	if (!c)
		return false;

	/* This session's late callbacks report failure through this flag alone. */
	a->session_dead = std::make_shared<std::atomic<bool>>(false);

	std::snprintf(a->connector, sizeof(a->connector), "%s", c->name);
	const uint32_t connector_id = c->id;
	struct macrdna_display_ctrl_resp resp;

	if (!ctrl(a, MACRDNA_DISP_MODES, a->connector, 0, 0, 0, &resp, "modes"))
		return false;
	const struct macrdna_display_modes_wire modes = resp.u.modes;
	uint32_t width_mm = modes.width_mm, height_mm = modes.height_mm;
	std::string name = std::string("macrdna ") + a->connector;

	if (ctrl(a, MACRDNA_DISP_MONITOR, a->connector, 0, 0, 0, &resp, "monitor") &&
	    resp.u.monitor.status == 0u) {
		char mon[MACRDNA_DISPLAY_MONITOR_NAME_BYTES + 1];
		std::memcpy(mon, resp.u.monitor.name, MACRDNA_DISPLAY_MONITOR_NAME_BYTES);
		mon[MACRDNA_DISPLAY_MONITOR_NAME_BYTES] = '\0';
		if (mon[0] != '\0')
			name = mon;
		if (width_mm == 0u || height_mm == 0u) {
			width_mm = resp.u.monitor.width_mm;
			height_mm = resp.u.monitor.height_mm;
		}
	}

	if (!ctrl(a, MACRDNA_DISP_OUTPUT_ON, a->connector, 0, 0, 0, &resp, "output on"))
		return false;
	a->output_on = true;
	const auto &rep = resp.u.report;
	const macrdna_display_connector_wire *lit = nullptr;
	for (uint32_t i = 0; i < std::min<uint32_t>(rep.connectors, MACRDNA_DISPLAY_CONNECTORS_MAX);
	     i++)
		if (std::strncmp(rep.connector[i].name, a->connector, sizeof(a->connector)) == 0)
			lit = &rep.connector[i];
	if (!lit || !lit->lit || lit->lit_width == 0u || lit->lit_height == 0u) {
		agent_log("connector %s did not light", a->connector);
		return false;
	}
	a->width = lit->lit_width;
	a->height = lit->lit_height;
	a->refresh_mhz =
		macrdna_display_resolve_refresh_mhz(lit->lit_refresh, &modes, a->width, a->height);
	a->session_epoch = rep.hotplug_epoch;
	agent_log("connector %s lit at %ux%u@%.3fHz", a->connector, a->width, a->height,
	          a->refresh_mhz / 1000.0);

	macrdna_display_ring_init(&a->ring, kRingSlots);
	for (Slot &s : a->slots) {
		s.agent = a;
		int32_t rc =
			macrdna_disp_client_surface_alloc(a->cli, a->width, a->height, &s.surf);
		if (rc != 0) {
			char eb[96];
			agent_log("surface alloc failed: %s", wire_err(rc, eb, sizeof(eb)));
			return false;
		}
		int mrc = macrdna_display_blit_target_create(
			a->mtl, s.surf.cpu_ptr, (size_t)s.surf.size, s.surf.width, s.surf.height,
			s.surf.stride, slot_backing_free, &s, &s.blit);
		if (mrc != 0) {
			agent_log("zero-copy Metal wrap failed (%d)", mrc);
			return false;
		}
	}

	if (!create_virtual_display(a, modes, name.c_str(), width_mm, height_mm, connector_id))
		return false;

	a->active.store(true, std::memory_order_release);
	if (!start_capture(a)) {
		return false;
	}
	agent_log("mirroring to %s", a->connector);
	return true;
}

bool parse_args(int argc, char **argv, Options *o, bool *help)
{
	for (int i = 1; i < argc; i++) {
		const char *arg = argv[i];
		auto need = [&](const char *flag) -> const char * {
			if (i + 1 >= argc) {
				std::fprintf(stderr, "macrdna-display-agent: %s requires a value\n",
				             flag);
				return nullptr;
			}
			return argv[++i];
		};
		if (!std::strcmp(arg, "-h") || !std::strcmp(arg, "--help")) {
			*help = true;
		} else if (!std::strcmp(arg, "--socket")) {
			o->socket_path = need(arg);
			if (!o->socket_path)
				return false;
		} else if (!std::strcmp(arg, "--connector")) {
			const char *v = need(arg);
			if (!v)
				return false;
			o->connector = v;
			if (o->connector.size() >= MACRDNA_SCANOUT_NAME_BYTES) {
				std::fprintf(stderr,
				             "macrdna-display-agent: connector name too long\n");
				return false;
			}
		} else if (!std::strcmp(arg, "--poll-ms")) {
			const char *v = need(arg);
			if (!v)
				return false;
			char *end = nullptr;
			errno = 0;
			unsigned long ms = std::strtoul(v, &end, 10);
			if (errno != 0 || end == v || *end != '\0' || ms == 0ul || ms > 60000ul) {
				std::fprintf(stderr,
				             "macrdna-display-agent: invalid --poll-ms '%s'\n", v);
				return false;
			}
			o->poll_ms = static_cast<uint32_t>(ms);
		} else {
			std::fprintf(stderr, "macrdna-display-agent: unknown option '%s'\n", arg);
			return false;
		}
	}
	return true;
}

/* Sleep in short slices so SIGINT/SIGTERM take effect promptly. */
void interruptible_sleep_ms(uint32_t ms)
{
	uint64_t deadline = now_ns() + static_cast<uint64_t>(ms) * 1000000ull;
	while (!g_stop) {
		const uint64_t t = now_ns();
		if (t >= deadline)
			break;
		const uint64_t left = deadline - t;
		struct timespec ts;
		const uint64_t slice = std::min<uint64_t>(left, 50ull * 1000000ull);
		ts.tv_sec = static_cast<time_t>(slice / 1000000000ull);
		ts.tv_nsec = static_cast<long>(slice % 1000000000ull);
		nanosleep(&ts, nullptr);
	}
}

} /* namespace */

int main(int argc, char **argv)
{
	Options opt;
	bool help = false;
	if (!parse_args(argc, argv, &opt, &help)) {
		print_usage(stderr);
		return 2;
	}
	if (help) {
		print_usage(stdout);
		return 0;
	}

	struct sigaction sa;
	std::memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGINT, &sa, nullptr);
	sigaction(SIGTERM, &sa, nullptr);
	signal(SIGPIPE, SIG_IGN);

	Agent *a = new Agent();
	a->opt = opt;

	@autoreleasepool {
		int mrc = macrdna_metal_ctx_create(&a->mtl);
		if (mrc != 0) {
			agent_log("Metal device unavailable (%d)", mrc);
			delete a;
			return 1;
		}

		uint64_t next_attempt_ns = 0;
		uint32_t retry_ms = kRetryMinMs;
		while (!g_stop) {
			@autoreleasepool {
				if (a->cli && macrdna_disp_client_is_gone(a->cli)) {
					agent_log("daemon connection lost");
					session_teardown(a);
					macrdna_disp_client_close(a->cli);
					a->cli = nullptr;
				}
				if (!a->cli) {
					int32_t rc =
						macrdna_disp_client_open(opt.socket_path, &a->cli);
					if (rc != 0) {
						a->cli = nullptr;
						char eb[96];
						agent_log("cannot connect to macrdnad: %s",
						          wire_err(rc, eb, sizeof(eb)));
						interruptible_sleep_ms(
							std::max<uint32_t>(opt.poll_ms, 1000u));
						continue;
					}
				}

				struct macrdna_display_ctrl_resp resp;
				if (!ctrl(a, MACRDNA_DISP_STATUS, "", 0, 0, 0, &resp, "status")) {
					interruptible_sleep_ms(
						std::max<uint32_t>(opt.poll_ms, 1000u));
					continue;
				}
				const uint32_t epoch = resp.u.report.hotplug_epoch;
				bool changed = false;
				if (a->active.load(std::memory_order_acquire)) {
					if (epoch != a->session_epoch || session_failed(a)) {
						agent_log("hotplug or capture change; rebuilding");
						changed = true;
					} else if (!mirror_output_intact(resp.u.report, a)) {
						agent_log("connector %s is no longer lit at %ux%u; "
						          "rebuilding",
						          a->connector, a->width, a->height);
						changed = true;
					}
				}
				if (changed)
					session_teardown(a);
				if (!a->active.load(std::memory_order_acquire) &&
				    now_ns() >= next_attempt_ns &&
				    pick_connector(resp.u.report, opt.connector)) {
					if (session_build(a, resp.u.report)) {
						retry_ms = kRetryMinMs;
					} else {
						session_teardown(a);
						next_attempt_ns =
							now_ns() + static_cast<uint64_t>(retry_ms) *
									   1000000ull;
						retry_ms = std::min(retry_ms * 2u, kRetryMaxMs);
					}
				}
			}
			interruptible_sleep_ms(opt.poll_ms);
		}

		agent_log("shutting down");
		session_teardown(a);
		macrdna_disp_client_close(a->cli);
		a->cli = nullptr;
		macrdna_metal_ctx_destroy(a->mtl);
		a->mtl = nullptr;
	}
	delete a;
	return 0;
}

#endif /* MACRDNA_DISPLAY_AGENT_NO_MAIN */
