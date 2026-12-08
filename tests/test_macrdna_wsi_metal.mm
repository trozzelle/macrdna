/*
 * macrdna Stage 2b: test_macrdna_wsi_metal.mm
 *
 * Offline test for libmacrdna_wsi_metal.dylib on Apple Silicon Metal using an
 * unattached CAMetalLayer and shm_open + MAP_SHARED slabs: argument
 * rejection, zero-copy FIFO presentation with fence/release ordering,
 * MAILBOX superseding, size/format mismatch render pass, and rapid
 * create/present/destroy teardown.
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include "macrdna_wsi_metal.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define CHECK(cond)                                                             \
	do {                                                                    \
		if (!(cond)) {                                                  \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, \
				#cond);                                         \
			return 1;                                               \
		}                                                               \
	} while (0)

static const size_t kPage = 16384u;
static unsigned g_shm_seq = 0;

static void *alloc_shm_slab(size_t size)
{
	char name[32];
	snprintf(name, sizeof(name), "/cm_w_%d_%u", (int)getpid(), ++g_shm_seq);

	int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
	if (fd < 0)
		return MAP_FAILED;
	(void)shm_unlink(name);

	if (ftruncate(fd, (off_t)size) != 0) {
		close(fd);
		return MAP_FAILED;
	}
	void *p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	return p;
}

/* Mock producer/consumer shared by wait_fn and release_fn. */
struct mock {
	pthread_mutex_t mu;
	pthread_cond_t  cv;
	uint64_t        waited[64];
	uint32_t        n_waited;
	uint32_t        released[64];
	uint32_t        n_released;
	bool            block_enabled;
	uint64_t        block_token;
	bool            block_entered;
	bool            block_open;
};

static void mock_init(mock *m)
{
	memset(m, 0, sizeof(*m));
	pthread_mutex_init(&m->mu, nullptr);
	pthread_cond_init(&m->cv, nullptr);
}

static void mock_fini(mock *m)
{
	pthread_cond_destroy(&m->cv);
	pthread_mutex_destroy(&m->mu);
}

static int mock_wait(void *ctx, uint64_t token, uint64_t timeout_ns)
{
	(void)timeout_ns;
	auto *m = static_cast<mock *>(ctx);
	pthread_mutex_lock(&m->mu);
	if (m->n_waited < 64u)
		m->waited[m->n_waited++] = token;
	if (m->block_enabled && token == m->block_token) {
		m->block_entered = true;
		pthread_cond_broadcast(&m->cv);
		while (!m->block_open)
			pthread_cond_wait(&m->cv, &m->mu);
	}
	pthread_mutex_unlock(&m->mu);
	return 0;
}

static void mock_release(void *ctx, uint32_t idx)
{
	auto *m = static_cast<mock *>(ctx);
	pthread_mutex_lock(&m->mu);
	if (m->n_released < 64u)
		m->released[m->n_released++] = idx;
	pthread_cond_broadcast(&m->cv);
	pthread_mutex_unlock(&m->mu);
}

static bool timed_wait_locked(mock *m, const struct timespec *deadline)
{
	return pthread_cond_timedwait(&m->cv, &m->mu, deadline) == 0;
}

static struct timespec deadline_in(int seconds)
{
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += seconds;
	return ts;
}

/* Wait (<= 10s) until at least n releases have been observed. */
static bool wait_released(mock *m, uint32_t n)
{
	struct timespec dl = deadline_in(10);
	pthread_mutex_lock(&m->mu);
	while (m->n_released < n) {
		if (!timed_wait_locked(m, &dl))
			break;
	}
	bool ok = m->n_released >= n;
	pthread_mutex_unlock(&m->mu);
	return ok;
}

static bool wait_blocked(mock *m)
{
	struct timespec dl = deadline_in(10);
	pthread_mutex_lock(&m->mu);
	while (!m->block_entered) {
		if (!timed_wait_locked(m, &dl))
			break;
	}
	bool ok = m->block_entered;
	pthread_mutex_unlock(&m->mu);
	return ok;
}

static void mock_unblock(mock *m)
{
	pthread_mutex_lock(&m->mu);
	m->block_open = true;
	pthread_cond_broadcast(&m->cv);
	pthread_mutex_unlock(&m->mu);
}

static CAMetalLayer *make_layer(uint32_t w, uint32_t h)
{
	CAMetalLayer *l = [CAMetalLayer layer];
	l.drawableSize = CGSizeMake(w, h);
	return l;
}

struct slabs {
	void    *ptr[16];
	uint32_t n;
	size_t   size;
};

static bool slabs_alloc(slabs *s, uint32_t n, uint32_t w, uint32_t h, uint32_t bpr)
{
	s->n = 0;
	size_t need = (size_t)bpr * h;
	s->size = (need + kPage - 1u) & ~(kPage - 1u);
	for (uint32_t i = 0; i < n; i++) {
		void *p = alloc_shm_slab(s->size);
		if (p == MAP_FAILED)
			return false;
		memset(p, (int)(0x10u * (i + 1u)), s->size);
		s->ptr[s->n++] = p;
	}
	(void)w;
	return true;
}

static void slabs_free(slabs *s)
{
	for (uint32_t i = 0; i < s->n; i++)
		munmap(s->ptr[i], s->size);
	s->n = 0;
}

static void fill_descs(macrdna_wsi_image_desc *d, const slabs *s, uint32_t w, uint32_t h,
		       uint32_t bpr, uint32_t fmt)
{
	for (uint32_t i = 0; i < s->n; i++) {
		d[i].cpu_ptr = s->ptr[i];
		d[i].map_size = s->size;
		d[i].width = w;
		d[i].height = h;
		d[i].bytes_per_row = bpr;
		d[i].vk_format = fmt;
	}
}

static int test_invalid_args(void)
{
	CHECK(macrdna_wsi_metal_abi_version() == MACRDNA_WSI_METAL_ABI_VERSION);
	CHECK(macrdna_wsi_metal_abi_version() == 1u);

	CAMetalLayer *layer = make_layer(256, 256);
	slabs s;
	CHECK(slabs_alloc(&s, 3, 256, 256, 1024));
	macrdna_wsi_image_desc d[17];
	fill_descs(d, &s, 256, 256, 1024, MACRDNA_WSI_FMT_B8G8R8A8_UNORM);
	for (int i = 3; i < 17; i++)
		d[i] = d[0];

	mock m;
	mock_init(&m);
	macrdna_wsi_metal *w = nullptr;
	const uint32_t fifo = MACRDNA_WSI_PRESENT_FIFO;

	CHECK(macrdna_wsi_metal_create(layer, d, 3, fifo, mock_wait, mock_release, &m, nullptr) ==
	      -EINVAL);
	CHECK(macrdna_wsi_metal_create(nullptr, d, 3, fifo, mock_wait, mock_release, &m, &w) ==
	      -EINVAL);
	CHECK(w == nullptr);
	NSObject *not_layer = [[NSObject alloc] init];
	CHECK(macrdna_wsi_metal_create(not_layer, d, 3, fifo, mock_wait, mock_release, &m, &w) ==
	      -EINVAL);
	[not_layer release];
	CHECK(macrdna_wsi_metal_create(layer, nullptr, 3, fifo, mock_wait, mock_release, &m, &w) ==
	      -EINVAL);
	CHECK(macrdna_wsi_metal_create(layer, d, 0, fifo, mock_wait, mock_release, &m, &w) ==
	      -EINVAL);
	CHECK(macrdna_wsi_metal_create(layer, d, 17, fifo, mock_wait, mock_release, &m, &w) ==
	      -EINVAL);
	CHECK(macrdna_wsi_metal_create(layer, d, 3, 3u, mock_wait, mock_release, &m, &w) ==
	      -EINVAL);
	CHECK(macrdna_wsi_metal_create(layer, d, 3, fifo, mock_wait, nullptr, &m, &w) == -EINVAL);

	macrdna_wsi_image_desc bad[3];
	auto reset = [&]() { memcpy(bad, d, sizeof(bad)); };

	reset(); bad[1].width = 0;
	CHECK(macrdna_wsi_metal_create(layer, bad, 3, fifo, mock_wait, mock_release, &m, &w) ==
	      -EINVAL);
	reset(); bad[1].height = 0;
	CHECK(macrdna_wsi_metal_create(layer, bad, 3, fifo, mock_wait, mock_release, &m, &w) ==
	      -EINVAL);
	reset(); bad[1].bytes_per_row = 0;
	CHECK(macrdna_wsi_metal_create(layer, bad, 3, fifo, mock_wait, mock_release, &m, &w) ==
	      -EINVAL);
	reset(); bad[0].bytes_per_row = 512; /* < width * 4 */
	CHECK(macrdna_wsi_metal_create(layer, bad, 3, fifo, mock_wait, mock_release, &m, &w) ==
	      -EINVAL);
	reset(); bad[2].cpu_ptr = (uint8_t *)s.ptr[2] + 4096;
	CHECK(macrdna_wsi_metal_create(layer, bad, 3, fifo, mock_wait, mock_release, &m, &w) ==
	      -EINVAL);
	reset(); bad[2].cpu_ptr = nullptr;
	CHECK(macrdna_wsi_metal_create(layer, bad, 3, fifo, mock_wait, mock_release, &m, &w) ==
	      -EINVAL);
	reset(); bad[1].map_size = s.size - 4096;
	CHECK(macrdna_wsi_metal_create(layer, bad, 3, fifo, mock_wait, mock_release, &m, &w) ==
	      -EINVAL);
	reset(); bad[1].map_size = 0;
	CHECK(macrdna_wsi_metal_create(layer, bad, 3, fifo, mock_wait, mock_release, &m, &w) ==
	      -EINVAL);
	reset(); bad[1].map_size = kPage; /* aligned but < bytes_per_row * height */
	CHECK(macrdna_wsi_metal_create(layer, bad, 3, fifo, mock_wait, mock_release, &m, &w) ==
	      -EINVAL);
	reset(); bad[1].vk_format = 9999;
	CHECK(macrdna_wsi_metal_create(layer, bad, 3, fifo, mock_wait, mock_release, &m, &w) ==
	      -EINVAL);
	reset(); bad[0].vk_format = 9999;
	CHECK(macrdna_wsi_metal_create(layer, bad, 3, fifo, mock_wait, mock_release, &m, &w) ==
	      -EINVAL);
	reset(); bad[2].width = 128; /* mixed extents */
	CHECK(macrdna_wsi_metal_create(layer, bad, 3, fifo, mock_wait, mock_release, &m, &w) ==
	      -EINVAL);
	CHECK(w == nullptr);

	CHECK(macrdna_wsi_metal_present(nullptr, 0, 0) == -EINVAL);
	CHECK(macrdna_wsi_metal_get_stats(nullptr, nullptr) == -EINVAL);
	macrdna_wsi_metal_destroy(nullptr);

	/* A valid create still works after all the rejected ones, then rejects bad index. */
	CHECK(macrdna_wsi_metal_create(layer, d, 3, fifo, mock_wait, mock_release, &m, &w) == 0);
	CHECK(w != nullptr);
	CHECK(macrdna_wsi_metal_present(w, 3, 0) == -EINVAL);
	macrdna_wsi_stats st;
	CHECK(macrdna_wsi_metal_get_stats(w, nullptr) == -EINVAL);
	CHECK(macrdna_wsi_metal_get_stats(w, &st) == 0);
	CHECK(st.frames_enqueued == 0u);
	macrdna_wsi_metal_destroy(w);
	CHECK(m.n_released == 0u);

	mock_fini(&m);
	slabs_free(&s);
	return 0;
}

static int test_layer_extent(void)
{
	CAMetalLayer *layer = make_layer(320, 200);
	uint32_t w = 0, h = 0;
	float scale = 0.0f;
	CHECK(macrdna_wsi_metal_query_layer_extent(layer, &w, &h, &scale) == 0);
	CHECK(w == 320u && h == 200u);
	CHECK(scale > 0.0f);
	CHECK(macrdna_wsi_metal_query_layer_extent(layer, &w, &h, nullptr) == 0);

	/* Unset drawableSize falls back to bounds * contentsScale. */
	CAMetalLayer *bare = [CAMetalLayer layer];
	bare.contentsScale = 2.0;
	bare.bounds = CGRectMake(0, 0, 100, 50);
	bare.drawableSize = CGSizeMake(0, 0);
	CHECK(macrdna_wsi_metal_query_layer_extent(bare, &w, &h, &scale) == 0);
	CHECK(w == 200u && h == 100u);
	CHECK(scale == 2.0f);

	CHECK(macrdna_wsi_metal_query_layer_extent(nullptr, &w, &h, &scale) == -EINVAL);
	CHECK(macrdna_wsi_metal_query_layer_extent(layer, nullptr, &h, &scale) == -EINVAL);
	CHECK(macrdna_wsi_metal_query_layer_extent(layer, &w, nullptr, &scale) == -EINVAL);
	NSObject *not_layer = [[NSObject alloc] init];
	CHECK(macrdna_wsi_metal_query_layer_extent(not_layer, &w, &h, &scale) == -EINVAL);
	[not_layer release];
	return 0;
}

static int test_fifo_zero_copy(void)
{
	CAMetalLayer *layer = make_layer(256, 256);
	slabs s;
	CHECK(slabs_alloc(&s, 3, 256, 256, 1024));
	macrdna_wsi_image_desc d[3];
	fill_descs(d, &s, 256, 256, 1024, MACRDNA_WSI_FMT_B8G8R8A8_UNORM);

	mock m;
	mock_init(&m);
	macrdna_wsi_metal *w = nullptr;
	CHECK(macrdna_wsi_metal_create(layer, d, 3, MACRDNA_WSI_PRESENT_FIFO, mock_wait,
				       mock_release, &m, &w) == 0);

	macrdna_wsi_stats st;
	CHECK(macrdna_wsi_metal_get_stats(w, &st) == 0);
	CHECK(st.all_zero_copy);
	CHECK(layer.pixelFormat == MTLPixelFormatBGRA8Unorm);
	CHECK(layer.framebufferOnly == NO);
	CHECK(layer.displaySyncEnabled == YES);

	/* Swapchain discipline: reuse an image only after its release callback. */
	const uint32_t frames = 10;
	for (uint32_t i = 0; i < frames; i++) {
		if (i >= 3u)
			CHECK(wait_released(&m, i - 2u));
		CHECK(macrdna_wsi_metal_present(w, i % 3u, 1000u + i) == 0);
	}
	CHECK(wait_released(&m, frames));

	pthread_mutex_lock(&m.mu);
	CHECK(m.n_waited == frames);
	CHECK(m.n_released == frames);
	for (uint32_t i = 0; i < frames; i++) {
		CHECK(m.waited[i] == 1000u + i);
		CHECK(m.released[i] == i % 3u);
	}
	pthread_mutex_unlock(&m.mu);

	CHECK(macrdna_wsi_metal_get_stats(w, &st) == 0);
	CHECK(st.frames_enqueued == frames);
	CHECK(st.frames_presented == frames);
	CHECK(st.frames_dropped == 0u);
	CHECK(st.fence_timeouts == 0u);
	CHECK(st.drawable_misses == 0u);
	CHECK(st.all_zero_copy);

	macrdna_wsi_metal_destroy(w);
	mock_fini(&m);
	slabs_free(&s);
	return 0;
}

static int test_mailbox_supersede(void)
{
	CAMetalLayer *layer = make_layer(256, 256);
	slabs s;
	CHECK(slabs_alloc(&s, 3, 256, 256, 1024));
	macrdna_wsi_image_desc d[3];
	fill_descs(d, &s, 256, 256, 1024, MACRDNA_WSI_FMT_B8G8R8A8_UNORM);

	mock m;
	mock_init(&m);
	m.block_enabled = true;
	m.block_token = 100u;

	macrdna_wsi_metal *w = nullptr;
	CHECK(macrdna_wsi_metal_create(layer, d, 3, MACRDNA_WSI_PRESENT_MAILBOX, mock_wait,
				       mock_release, &m, &w) == 0);
	CHECK(layer.displaySyncEnabled == NO);

	CHECK(macrdna_wsi_metal_present(w, 0, 100u) == 0);
	CHECK(wait_blocked(&m)); /* worker picked up frame 0 and is parked in the fence wait */

	CHECK(macrdna_wsi_metal_present(w, 1, 101u) == 0);
	CHECK(macrdna_wsi_metal_present(w, 2, 102u) == 0);

	/* Frame 1 must be released right away, without frame 0 having completed. */
	CHECK(wait_released(&m, 1));
	pthread_mutex_lock(&m.mu);
	CHECK(m.n_released == 1u);
	CHECK(m.released[0] == 1u);
	pthread_mutex_unlock(&m.mu);

	macrdna_wsi_stats st;
	CHECK(macrdna_wsi_metal_get_stats(w, &st) == 0);
	CHECK(st.frames_enqueued == 3u);
	CHECK(st.frames_dropped == 1u);

	mock_unblock(&m);
	CHECK(wait_released(&m, 3));

	pthread_mutex_lock(&m.mu);
	CHECK(m.n_waited == 2u);
	CHECK(m.waited[0] == 100u);
	CHECK(m.waited[1] == 102u);
	CHECK(m.released[1] == 0u);
	CHECK(m.released[2] == 2u);
	pthread_mutex_unlock(&m.mu);

	CHECK(macrdna_wsi_metal_get_stats(w, &st) == 0);
	CHECK(st.frames_presented == 2u);
	CHECK(st.frames_dropped == 1u);
	CHECK(st.all_zero_copy);

	macrdna_wsi_metal_destroy(w);
	mock_fini(&m);
	slabs_free(&s);
	return 0;
}

static int run_mismatch(uint32_t layer_w, uint32_t layer_h, uint32_t img_w, uint32_t img_h,
			uint32_t fmt, MTLPixelFormat expect_layer_fmt)
{
	CAMetalLayer *layer = make_layer(layer_w, layer_h);
	const uint32_t bpr = img_w * 4u;
	slabs s;
	CHECK(slabs_alloc(&s, 2, img_w, img_h, bpr));
	macrdna_wsi_image_desc d[2];
	fill_descs(d, &s, img_w, img_h, bpr, fmt);

	mock m;
	mock_init(&m);
	macrdna_wsi_metal *w = nullptr;
	CHECK(macrdna_wsi_metal_create(layer, d, 2, MACRDNA_WSI_PRESENT_IMMEDIATE, mock_wait,
				       mock_release, &m, &w) == 0);
	CHECK(layer.pixelFormat == expect_layer_fmt);
	CHECK(layer.displaySyncEnabled == NO);

	for (uint32_t i = 0; i < 4; i++) {
		if (i >= 2u)
			CHECK(wait_released(&m, i - 1u));
		CHECK(macrdna_wsi_metal_present(w, i % 2u, 7u + i) == 0);
	}
	CHECK(wait_released(&m, 4));

	macrdna_wsi_stats st;
	CHECK(macrdna_wsi_metal_get_stats(w, &st) == 0);
	CHECK(st.frames_enqueued == 4u);
	CHECK(st.frames_presented == 4u);
	CHECK(st.drawable_misses == 0u);
	CHECK(st.all_zero_copy);

	macrdna_wsi_metal_destroy(w);
	mock_fini(&m);
	slabs_free(&s);
	return 0;
}

static int test_render_pass_fallback(void)
{
	/* 512x512 source onto a 256x256 layer: scaled draw. */
	CHECK(run_mismatch(256, 256, 512, 512, MACRDNA_WSI_FMT_B8G8R8A8_UNORM,
			   MTLPixelFormatBGRA8Unorm) == 0);
	/* Same extent but RGBA8 source on a BGRA layer: swizzling draw. */
	CHECK(run_mismatch(256, 256, 256, 256, MACRDNA_WSI_FMT_R8G8B8A8_UNORM,
			   MTLPixelFormatBGRA8Unorm) == 0);
	CHECK(run_mismatch(256, 256, 256, 256, MACRDNA_WSI_FMT_R8G8B8A8_SRGB,
			   MTLPixelFormatBGRA8Unorm_sRGB) == 0);
	return 0;
}

static int test_other_formats(void)
{
	CHECK(run_mismatch(64, 64, 64, 64, MACRDNA_WSI_FMT_B8G8R8A8_SRGB,
			   MTLPixelFormatBGRA8Unorm_sRGB) == 0);
	CHECK(run_mismatch(64, 64, 64, 64, MACRDNA_WSI_FMT_A2B10G10R10_UNORM,
			   MTLPixelFormatRGB10A2Unorm) == 0);
	return 0;
}

static int test_fence_failure_releases(void)
{
	/* wait_fn returning non-zero must release the frame and count a timeout. */
	CAMetalLayer *layer = make_layer(256, 256);
	slabs s;
	CHECK(slabs_alloc(&s, 2, 256, 256, 1024));
	macrdna_wsi_image_desc d[2];
	fill_descs(d, &s, 256, 256, 1024, MACRDNA_WSI_FMT_B8G8R8A8_UNORM);

	mock m;
	mock_init(&m);
	macrdna_wsi_metal *w = nullptr;
	CHECK(macrdna_wsi_metal_create(
		      layer, d, 2, MACRDNA_WSI_PRESENT_FIFO,
		      [](void *ctx, uint64_t, uint64_t) -> int {
			      (void)ctx;
			      return -ETIMEDOUT;
		      },
		      mock_release, &m, &w) == 0);
	CHECK(macrdna_wsi_metal_present(w, 0, 1) == 0);
	CHECK(wait_released(&m, 1));
	macrdna_wsi_stats st;
	CHECK(macrdna_wsi_metal_get_stats(w, &st) == 0);
	CHECK(st.fence_timeouts == 1u);
	CHECK(st.frames_presented == 0u);
	macrdna_wsi_metal_destroy(w);
	mock_fini(&m);
	slabs_free(&s);
	return 0;
}

static int test_rapid_teardown(void)
{
	for (int iter = 0; iter < 8; iter++) {
		const uint32_t mode = (uint32_t)(iter % 3);
		CAMetalLayer *layer = make_layer(256, 256);
		slabs s;
		CHECK(slabs_alloc(&s, 3, 256, 256, 1024));
		macrdna_wsi_image_desc d[3];
		fill_descs(d, &s, 256, 256, 1024, MACRDNA_WSI_FMT_B8G8R8A8_UNORM);

		mock m;
		mock_init(&m);
		macrdna_wsi_metal *w = nullptr;
		CHECK(macrdna_wsi_metal_create(layer, d, 3, mode, mock_wait, mock_release, &m,
					       &w) == 0);
		/* In MAILBOX mode only the newest frame survives; others are dropped. */
		for (uint32_t i = 0; i < 3; i++)
			CHECK(macrdna_wsi_metal_present(w, i, 50u + i) == 0);

		macrdna_wsi_metal_destroy(w);

		/* Every accepted frame is released exactly once by the time destroy returns. */
		CHECK(m.n_released == 3u);
		uint32_t seen = 0;
		for (uint32_t i = 0; i < m.n_released; i++)
			seen |= 1u << m.released[i];
		CHECK(seen == 0x7u);

		mock_fini(&m);
		slabs_free(&s);
	}

	/* Destroy right after the worker's fence wait is released, with frames still queued. */
	{
		CAMetalLayer *layer = make_layer(256, 256);
		slabs s;
		CHECK(slabs_alloc(&s, 3, 256, 256, 1024));
		macrdna_wsi_image_desc d[3];
		fill_descs(d, &s, 256, 256, 1024, MACRDNA_WSI_FMT_B8G8R8A8_UNORM);
		mock m;
		mock_init(&m);
		m.block_enabled = true;
		m.block_token = 1u;
		macrdna_wsi_metal *w = nullptr;
		CHECK(macrdna_wsi_metal_create(layer, d, 3, MACRDNA_WSI_PRESENT_FIFO, mock_wait,
					       mock_release, &m, &w) == 0);
		CHECK(macrdna_wsi_metal_present(w, 0, 1u) == 0);
		CHECK(wait_blocked(&m));
		CHECK(macrdna_wsi_metal_present(w, 1, 2u) == 0);
		CHECK(macrdna_wsi_metal_present(w, 2, 3u) == 0);
		mock_unblock(&m);
		macrdna_wsi_metal_destroy(w);
		CHECK(m.n_released == 3u);
		mock_fini(&m);
		slabs_free(&s);
	}
	return 0;
}

#define RUN(fn)                                                         \
	do {                                                            \
		@autoreleasepool {                                      \
			if (fn() != 0) {                                \
				fprintf(stderr, "FAILED: %s\n", #fn);   \
				return 1;                               \
			}                                               \
		}                                                       \
		printf("PASS %s\n", #fn);                               \
	} while (0)

int main(void)
{
	RUN(test_invalid_args);
	RUN(test_layer_extent);
	RUN(test_fifo_zero_copy);
	RUN(test_mailbox_supersede);
	RUN(test_render_pass_fallback);
	RUN(test_other_formats);
	RUN(test_fence_failure_releases);
	RUN(test_rapid_teardown);
	printf("ALL PASS\n");
	return 0;
}
