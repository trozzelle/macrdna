/*
 * Offline ASan/UBSan test suite for Wire v2 display surface staging ops
 * (MACRDNA_OP_DISPLAY_SURFACE_ALLOC 0x22, FREE 0x23, PRESENT 0x24):
 * Slab Bundle SCM_RIGHTS delivery, budget accounting that follows the real life of a
 * surface's backing memory, rect/move bounds checks, surface operations that never wait for
 * control-plane operations, owner validation, and teardown ordering.
 *
 * The dispatcher source is compiled into this test so the surface id wrap test can place the
 * id counter next to its wrap point.
 *
 * Usage: test_macrdna_display_surfaces [name-substring]   (default: run every test)
 */
#include "macrdna_slab_pool.h"
#include "macrdna_wire.h"
#include "macrdnad_display.c"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* Client call deadline: long enough for a loaded machine, short enough to fail a stall. */
#define CALL_TIMEOUT_MS 5000u

/* A point the fake hardware blocks at while the test holds it closed. */
struct gate {
	pthread_mutex_t lock;
	pthread_cond_t  cv;
	bool            closed;  /* callers block while closed */
	unsigned        entered; /* callers that have reached the gate */
};

static void gate_init(struct gate *g)
{
	memset(g, 0, sizeof(*g));
	pthread_mutex_init(&g->lock, NULL);
	pthread_cond_init(&g->cv, NULL);
}

static void gate_fini(struct gate *g)
{
	pthread_cond_destroy(&g->cv);
	pthread_mutex_destroy(&g->lock);
}

static void gate_close(struct gate *g)
{
	pthread_mutex_lock(&g->lock);
	g->closed = true;
	pthread_mutex_unlock(&g->lock);
}

static void gate_open(struct gate *g)
{
	pthread_mutex_lock(&g->lock);
	g->closed = false;
	pthread_cond_broadcast(&g->cv);
	pthread_mutex_unlock(&g->lock);
}

/* Fake hardware side: record the arrival, then wait for the gate to open. */
static void gate_pass(struct gate *g)
{
	pthread_mutex_lock(&g->lock);
	g->entered++;
	pthread_cond_broadcast(&g->cv);
	while (g->closed)
		pthread_cond_wait(&g->cv, &g->lock);
	pthread_mutex_unlock(&g->lock);
}

/* Test side: wait until `want` callers have reached the gate; false after timeout_ms. */
static bool gate_wait_entered(struct gate *g, unsigned want, unsigned timeout_ms)
{
	struct timespec deadline;
	clock_gettime(CLOCK_REALTIME, &deadline);
	deadline.tv_sec += timeout_ms / 1000u;
	deadline.tv_nsec += (long)(timeout_ms % 1000u) * 1000000L;
	if (deadline.tv_nsec >= 1000000000L) {
		deadline.tv_sec++;
		deadline.tv_nsec -= 1000000000L;
	}

	pthread_mutex_lock(&g->lock);
	while (g->entered < want) {
		if (pthread_cond_timedwait(&g->cv, &g->lock, &deadline) == ETIMEDOUT)
			break;
	}
	bool reached = g->entered >= want;
	pthread_mutex_unlock(&g->lock);
	return reached;
}

struct fake_hw_surface;

struct fake_slab_env {
	struct macrdna_slab_pool *pool;
	uint64_t                  next_iova;
	uint32_t                  present_calls;
	uint32_t                  last_rect_count;
	uint32_t                  last_move_count;

	/* Server threads update these while the test thread reads them. */
	atomic_uint               active_surfaces; /* backing memory not freed yet */
	atomic_uint               alloc_calls;
	atomic_uint               release_calls;   /* surface_release() calls */
	atomic_uint               stop_calls;
	atomic_uint               clock;           /* orders the ticks below */
	atomic_uint               stop_tick;
	atomic_uint               release_tick;      /* first surface_release() */
	atomic_uint               present_done_tick; /* newest surface_present() return */
	atomic_bool               fail_next_alloc;    /* surface_alloc() fails with -ENOMEM */
	atomic_bool               misreport_next_cpu; /* report a CPU address outside every slab */
	struct fake_hw_surface   *last_surface;       /* newest surface_alloc() result */

	struct gate               status_gate;  /* DISPLAY_CTRL STATUS blocks here */
	struct gate               alloc_gate;   /* surface_alloc() blocks here */
	struct gate               present_gate; /* surface_present() blocks here */
};

static unsigned env_tick(struct fake_slab_env *env)
{
	return atomic_fetch_add(&env->clock, 1u) + 1u;
}

static int test_alloc_slab(void *ctx, size_t requested_bytes, struct macrdna_slab_backing *out)
{
	struct fake_slab_env *env = (struct fake_slab_env *)ctx;
	char name[64];
	static atomic_uint seq = 0;
	snprintf(name, sizeof(name), "/macrdna_dsurf_%d_%u", (int)getpid(),
		 atomic_fetch_add(&seq, 1u) + 1u);
	int fd = shm_open(name, O_CREAT | O_RDWR | O_EXCL, 0600);
	if (fd < 0)
		return -1;
	shm_unlink(name);
	if (ftruncate(fd, (off_t)requested_bytes) != 0) {
		close(fd);
		return -1;
	}
	void *p = mmap(NULL, requested_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED) {
		close(fd);
		return -1;
	}
	out->cpu_base = (uint8_t *)p;
	out->size     = requested_bytes;
	out->shm_fd   = fd;
	out->nsegments = 1;
	out->segments[0].iova = env->next_iova;
	out->segments[0].len  = requested_bytes;
	env->next_iova += requested_bytes;
	return 0;
}

/* Four 2 MiB slabs at most: room for eight 1 MiB surfaces. */
static void fake_env_open(struct fake_slab_env *env)
{
	memset(env, 0, sizeof(*env));
	env->next_iova = 0x10000000ULL;
	gate_init(&env->status_gate);
	gate_init(&env->alloc_gate);
	gate_init(&env->present_gate);

	struct macrdna_slab_pool_config pcfg = {
		.initial_slabs   = 2,
		.max_slabs       = 4,
		.slab_size_bytes = 2ULL << 20, /* 2 MiB slabs */
		.page_size       = 16384ULL,
	};
	struct macrdna_slab_allocator_ops aops = {
		.ctx        = env,
		.alloc_slab = test_alloc_slab,
	};
	assert(macrdna_slab_pool_create(&pcfg, &aops, &env->pool) == 0);
}

/* Every surface's backing memory must be back in the pool by now. */
static void fake_env_close(struct fake_slab_env *env)
{
	assert(atomic_load(&env->active_surfaces) == 0u);
	struct macrdna_slab_pool_stats st;
	macrdna_slab_pool_get_stats(env->pool, &st);
	assert(st.used_bytes == 0u);
	macrdna_slab_pool_destroy(env->pool);
	gate_fini(&env->status_gate);
	gate_fini(&env->alloc_gate);
	gate_fini(&env->present_gate);
}

static int env_va_to_slab(void *ctx, const void *va, uint32_t *slab_id,
			  uint64_t *slab_off, uint64_t *slab_rem)
{
	struct fake_slab_env *env = (struct fake_slab_env *)ctx;
	return macrdna_slab_pool_va_to_slab(env->pool, va, slab_id, slab_off, slab_rem);
}

static int env_slab_fd(void *ctx, uint32_t slab_id, size_t *slab_size)
{
	struct fake_slab_env *env = (struct fake_slab_env *)ctx;
	return macrdna_slab_pool_slab_fd(env->pool, slab_id, slab_size);
}

/*
 * A surface's backing memory lives until its last reference drops, like the driver's; the
 * display is told when that happens.
 */
struct fake_hw_surface {
	struct fake_slab_env *env;
	void                 *cpu_addr;
	atomic_uint           refs;
	void                (*backing_released)(void *release_ctx);
	void                 *release_ctx;
};

static void fake_surface_hold(struct fake_hw_surface *hs)
{
	atomic_fetch_add(&hs->refs, 1u);
}

static void fake_surface_unref(struct fake_hw_surface *hs)
{
	if (atomic_fetch_sub(&hs->refs, 1u) != 1u)
		return;
	struct fake_slab_env *env = hs->env;
	assert(macrdna_slab_pool_free(env->pool, hs->cpu_addr) == 0);
	atomic_fetch_sub(&env->active_surfaces, 1u);
	hs->backing_released(hs->release_ctx);
	free(hs);
}

static int fake_status(void *hw_ctx, struct macrdna_display_report_wire *out)
{
	struct fake_slab_env *env = (struct fake_slab_env *)hw_ctx;
	gate_pass(&env->status_gate);
	out->version = 1;
	return 0;
}

static void fake_stop(void *hw_ctx)
{
	struct fake_slab_env *env = (struct fake_slab_env *)hw_ctx;
	atomic_store(&env->stop_tick, env_tick(env));
	atomic_fetch_add(&env->stop_calls, 1u);
}

static int fake_surface_alloc(void *hw_ctx, uint32_t w, uint32_t h, uint32_t stride,
			      uint64_t aligned_size,
			      void (*backing_released)(void *release_ctx), void *release_ctx,
			      void **cpu_out, void **hw_surface_out)
{
	(void)w;
	(void)h;
	(void)stride;
	struct fake_slab_env *env = (struct fake_slab_env *)hw_ctx;
	atomic_fetch_add(&env->alloc_calls, 1u);
	gate_pass(&env->alloc_gate);
	if (atomic_exchange(&env->fail_next_alloc, false))
		return -MACRDNA_LX_ENOMEM;

	void *cpu = NULL;
	uint64_t iova = 0;
	int r = macrdna_slab_pool_alloc(env->pool, (size_t)aligned_size, &cpu, &iova);
	if (r != 0)
		return -MACRDNA_LX_ENOMEM;
	struct fake_hw_surface *hs = (struct fake_hw_surface *)calloc(1, sizeof(*hs));
	assert(hs != NULL);
	hs->env = env;
	hs->cpu_addr = cpu;
	atomic_init(&hs->refs, 1u);
	hs->backing_released = backing_released;
	hs->release_ctx      = release_ctx;
	atomic_fetch_add(&env->active_surfaces, 1u);
	env->last_surface = hs;
	*cpu_out = atomic_exchange(&env->misreport_next_cpu, false)
			   ? (void *)((uintptr_t)cpu + (1ULL << 40))
			   : cpu;
	*hw_surface_out = hs;
	return 0;
}

static void fake_surface_release(void *hw_ctx, void *hw_surface)
{
	struct fake_slab_env *env = (struct fake_slab_env *)hw_ctx;
	unsigned first = 0;
	atomic_compare_exchange_strong(&env->release_tick, &first, env_tick(env));
	atomic_fetch_add(&env->release_calls, 1u);
	fake_surface_unref((struct fake_hw_surface *)hw_surface);
}

static int fake_surface_present(void *hw_ctx, void *hw_surface,
				const struct macrdna_display_rect_wire *rects, uint32_t rect_count,
				const struct macrdna_display_move_wire *moves, uint32_t move_count,
				uint64_t capture_ns,
				struct macrdna_display_stats_wire *stats_out)
{
	(void)rects;
	(void)moves;
	(void)capture_ns;
	struct fake_slab_env *env = (struct fake_slab_env *)hw_ctx;
	struct fake_hw_surface *hs = (struct fake_hw_surface *)hw_surface;
	env->present_calls++;
	env->last_rect_count = rect_count;
	env->last_move_count = move_count;
	gate_pass(&env->present_gate);
	/* The surface must outlive the call: ASan flags a surface freed underneath it. */
	assert(atomic_load(&hs->refs) > 0u);
	atomic_store(&env->present_done_tick, env_tick(env));
	stats_out->version = 3;
	stats_out->frames_received = env->present_calls;
	stats_out->frames_flipped  = env->present_calls;
	return 0;
}

static const struct macrdnad_display_ops g_surf_ops = {
	.status          = fake_status,
	.stop            = fake_stop,
	.surface_alloc   = fake_surface_alloc,
	.surface_release = fake_surface_release,
	.surface_present = fake_surface_present,
};

/* Serve flags: how a connection's owner tag behaves. */
#define CONN_NULL_OWNER         0x1u /* hand the dispatcher a NULL owner tag */
#define CONN_KEEP_ON_DISCONNECT 0x2u /* leave the owner's surfaces registered at disconnect */

struct srv_ctx {
	int                      fd;
	struct macrdnad_display *disp;
	struct macrdna_slab_ops  slab_ops;
	int                      owner_id;
	unsigned                 flags;
};

static void on_req(struct macrdna_peer *peer, const struct macrdna_msg_hdr *hdr,
		   const uint8_t *payload, void *user_ctx)
{
	struct srv_ctx *sc = (struct srv_ctx *)user_ctx;
	const void *owner = (sc->flags & CONN_NULL_OWNER) ? NULL : &sc->owner_id;
	switch (hdr->op) {
	case MACRDNA_OP_DISPLAY_CTRL:
		macrdnad_display_handle_ctrl(sc->disp, peer, hdr->req_id,
					     payload, hdr->payload_len);
		return;
	case MACRDNA_OP_DISPLAY_SURFACE_ALLOC:
		macrdnad_display_handle_surface_alloc(sc->disp, &sc->slab_ops, peer,
						      owner, hdr->req_id,
						      payload, hdr->payload_len);
		return;
	case MACRDNA_OP_DISPLAY_SURFACE_FREE:
		macrdnad_display_handle_surface_free(sc->disp, peer, owner,
						     hdr->req_id, payload, hdr->payload_len);
		return;
	case MACRDNA_OP_DISPLAY_PRESENT:
		macrdnad_display_handle_present(sc->disp, peer, owner,
						hdr->req_id, payload, hdr->payload_len);
		return;
	default:
		(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, -MACRDNA_LX_ENOTTY, NULL, 0);
		return;
	}
}

static void on_disc(struct macrdna_peer *peer, int32_t reason, void *user_ctx)
{
	(void)peer;
	(void)reason;
	struct srv_ctx *sc = (struct srv_ctx *)user_ctx;
	if (!(sc->flags & CONN_KEEP_ON_DISCONNECT))
		macrdnad_display_cleanup_owner(sc->disp, &sc->owner_id);
}

static void *srv_main(void *arg)
{
	struct srv_ctx *sc = (struct srv_ctx *)arg;
	struct macrdna_peer_callbacks cb = {
		.on_request    = on_req,
		.on_disconnect = on_disc,
	};
	(void)macrdna_peer_serve(sc->fd, &sc->slab_ops, &cb, sc);
	return NULL;
}

/* One wire connection to the display dispatcher, served on its own thread. */
struct surf_conn {
	struct srv_ctx         sc;
	pthread_t              srv;
	struct macrdna_client *cli;
};

static void surf_conn_open(struct surf_conn *c, struct fake_slab_env *env,
			   struct macrdnad_display *disp, int owner_id, unsigned flags)
{
	memset(c, 0, sizeof(*c));
	int sv[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	c->sc.fd       = sv[0];
	c->sc.disp     = disp;
	c->sc.slab_ops = (struct macrdna_slab_ops){
		.ctx = env, .va_to_slab = env_va_to_slab, .slab_fd = env_slab_fd,
	};
	c->sc.owner_id = owner_id;
	c->sc.flags    = flags;
	assert(pthread_create(&c->srv, NULL, srv_main, &c->sc) == 0);

	struct macrdna_client_opts copts = {
		.adopted_fd = sv[1],
		.flags      = MACRDNA_CLIENT_ADOPT_FD,
		.timeout_ms = CALL_TIMEOUT_MS,
	};
	assert(macrdna_client_open(&copts, &c->cli) == 0);
}

static void surf_conn_close(struct surf_conn *c)
{
	macrdna_client_close(c->cli);
	pthread_join(c->srv, NULL);
}

/* One SURFACE_ALLOC call; returns its status. */
static int32_t surf_alloc(struct macrdna_client *cli, uint32_t width, uint32_t height,
			  struct macrdna_display_surface_alloc_resp *resp)
{
	struct macrdna_display_surface_alloc_req areq = { .width = width, .height = height };
	struct macrdna_mmap_extent exts[16];
	struct macrdna_rpc_req rpc = {
		.op        = MACRDNA_OP_DISPLAY_SURFACE_ALLOC,
		.part0     = &areq,
		.part0_len = sizeof(areq),
	};
	struct macrdna_rpc_reply rep = {
		.part0     = (uint8_t *)resp,
		.part0_cap = sizeof(*resp),
		.part1     = (uint8_t *)exts,
		.part1_cap = sizeof(exts),
	};
	memset(resp, 0, sizeof(*resp));
	int32_t rc = macrdna_client_call_ex(cli, &rpc, &rep);
	return rc != 0 ? rc : rep.status;
}

/* 512x512 BGRA: exactly 1 MiB. */
static int32_t surf_alloc_mib(struct macrdna_client *cli,
			      struct macrdna_display_surface_alloc_resp *resp)
{
	return surf_alloc(cli, 512, 512, resp);
}

static int32_t surf_free(struct macrdna_client *cli, uint32_t surface_id)
{
	struct macrdna_display_surface_free_req freq = { .surface_id = surface_id };
	return macrdna_client_call(cli, MACRDNA_OP_DISPLAY_SURFACE_FREE,
				   &freq, sizeof(freq), NULL, 0);
}

/* PRESENT of one 64x64 rectangle at the surface origin. */
static int32_t surf_present(struct macrdna_client *cli, uint32_t surface_id)
{
	struct {
		struct macrdna_display_present_req hdr;
		struct macrdna_display_rect_wire   rect;
	} preq;
	struct macrdna_display_stats_wire stats;
	memset(&preq, 0, sizeof(preq));
	preq.hdr.surface_id = surface_id;
	preq.hdr.rect_count = 1;
	preq.rect.width  = 64;
	preq.rect.height = 64;
	return macrdna_client_call(cli, MACRDNA_OP_DISPLAY_PRESENT,
				   &preq, sizeof(preq), &stats, sizeof(stats));
}

static int32_t ctrl_status(struct macrdna_client *cli)
{
	struct macrdna_display_ctrl_req req;
	struct macrdna_display_ctrl_resp resp;
	memset(&req, 0, sizeof(req));
	req.subop = MACRDNA_DISP_STATUS;
	return macrdna_client_call(cli, MACRDNA_OP_DISPLAY_CTRL, &req, sizeof(req),
				   &resp, sizeof(resp));
}

/* A call that blocks inside the fake hardware runs on its own thread. */
struct async_call {
	pthread_t thread;
	int32_t (*fn)(struct async_call *self);
	struct macrdna_client *cli;
	uint32_t               surface_id;
	struct macrdnad_display *disp;
	const void              *owner;
	int32_t                  result;
};

static void *async_main(void *arg)
{
	struct async_call *a = (struct async_call *)arg;
	a->result = a->fn(a);
	return NULL;
}

static void async_start(struct async_call *a, int32_t (*fn)(struct async_call *self))
{
	a->fn = fn;
	assert(pthread_create(&a->thread, NULL, async_main, a) == 0);
}

static int32_t async_join(struct async_call *a)
{
	pthread_join(a->thread, NULL);
	return a->result;
}

static int32_t async_ctrl_status(struct async_call *a)
{
	return ctrl_status(a->cli);
}

static int32_t async_alloc_mib(struct async_call *a)
{
	struct macrdna_display_surface_alloc_resp resp;
	return surf_alloc_mib(a->cli, &resp);
}

static int32_t async_present(struct async_call *a)
{
	return surf_present(a->cli, a->surface_id);
}

static int32_t async_cleanup_owner(struct async_call *a)
{
	macrdnad_display_cleanup_owner(a->disp, a->owner);
	return 0;
}

/* Place the dispatcher's surface id counter. */
static void set_next_surface_id(struct macrdnad_display *disp, uint32_t next)
{
	pthread_mutex_lock(&disp->surface_lock);
	disp->next_surface_id = next;
	pthread_mutex_unlock(&disp->surface_lock);
}

static void test_surface_alloc_budget_present_and_disconnect(void)
{
	struct fake_slab_env env;
	fake_env_open(&env);

	struct macrdnad_display *disp = macrdnad_display_create(&g_surf_ops, &env, true);
	assert(disp != NULL);
	/* Cap display surfaces at 2 MiB so a 3rd 1 MiB surface fails with -ENOSPC */
	macrdnad_display_set_surface_budget(disp, 2ULL << 20);

	int sv[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	struct srv_ctx sc = {
		.fd = sv[0],
		.disp = disp,
		.slab_ops = { .ctx = &env, .va_to_slab = env_va_to_slab, .slab_fd = env_slab_fd },
		.owner_id = 1,
	};
	pthread_t th;
	assert(pthread_create(&th, NULL, srv_main, &sc) == 0);

	struct macrdna_client_opts copts = {
		.adopted_fd = sv[1],
		.flags      = MACRDNA_CLIENT_ADOPT_FD,
		.timeout_ms = 2000,
	};
	struct macrdna_client *cli = NULL;
	assert(macrdna_client_open(&copts, &cli) == 0);

	/* 1. Allocate 512x512 BGRA (2048 stride * 512 = 1 MiB) and map zero-copy via Slab Bundle */
	struct macrdna_display_surface_alloc_req areq = { .width = 512, .height = 512, .stride = 0 };
	struct macrdna_display_surface_alloc_resp aresp = {0};
	struct macrdna_mmap_extent exts[16];
	struct macrdna_rpc_req rpc = {
		.op        = MACRDNA_OP_DISPLAY_SURFACE_ALLOC,
		.part0     = &areq,
		.part0_len = sizeof(areq),
	};
	struct macrdna_rpc_reply rep = {
		.part0     = (uint8_t *)&aresp,
		.part0_cap = sizeof(aresp),
		.part1     = (uint8_t *)exts,
		.part1_cap = sizeof(exts),
	};
	assert(macrdna_client_call_ex(cli, &rpc, &rep) == 0 && rep.status == 0);
	assert(aresp.surface_id == 1u && aresp.stride == 2048u && aresp.size == (1ULL << 20));
	assert(aresp.nextents == 1u);

	struct macrdna_map_req mreq = {
		.length   = aresp.size,
		.prot     = PROT_READ | PROT_WRITE,
		.extents  = exts,
		.nextents = aresp.nextents,
	};
	void *mapped = NULL;
	assert(macrdna_client_map(cli, &mreq, &mapped) == 0 && mapped != NULL);
	memset(mapped, 0x5A, 4096);
	assert(munmap(mapped, (size_t)aresp.size) == 0);

	/* 2. Allocate 2nd 1 MiB surface (hits 2 MiB budget exactly) */
	struct macrdna_display_surface_alloc_resp aresp2 = {0};
	rep.part0 = (uint8_t *)&aresp2;
	rep.part0_cap = sizeof(aresp2);
	assert(macrdna_client_call_ex(cli, &rpc, &rep) == 0 && rep.status == 0);
	assert(aresp2.surface_id == 2u);

	/* 3. 3rd 1 MiB surface must fail with -ENOSPC */
	struct macrdna_display_surface_alloc_resp aresp3 = {0};
	rep.part0 = (uint8_t *)&aresp3;
	rep.part0_cap = sizeof(aresp3);
	assert(macrdna_client_call_ex(cli, &rpc, &rep) == 0 && rep.status == -MACRDNA_LX_ENOSPC);

	/* 4. Present with valid rect + move succeeds; out-of-bounds rect fails with -EINVAL */
	struct {
		struct macrdna_display_present_req hdr;
		struct macrdna_display_rect_wire   rect;
		struct macrdna_display_move_wire   move;
	} preq;
	memset(&preq, 0, sizeof(preq));
	preq.hdr.surface_id = aresp.surface_id;
	preq.hdr.rect_count = 1;
	preq.hdr.move_count = 1;
	preq.rect.x = 16; preq.rect.y = 16; preq.rect.width = 64; preq.rect.height = 64;
	preq.move.x = 0; preq.move.y = 64; preq.move.width = 512; preq.move.height = 128; preq.move.src_y = 0;

	struct macrdna_display_stats_wire pstats = {0};
	assert(macrdna_client_call(cli, MACRDNA_OP_DISPLAY_PRESENT,
				   &preq, sizeof(preq), &pstats, sizeof(pstats)) == 0);
	assert(pstats.frames_flipped == 1 && env.last_rect_count == 1 && env.last_move_count == 1);

	preq.rect.x = 500; preq.rect.width = 64; /* exceeds 512 */
	assert(macrdna_client_call(cli, MACRDNA_OP_DISPLAY_PRESENT,
				   &preq, sizeof(preq), &pstats, sizeof(pstats)) == -MACRDNA_LX_EINVAL);

	/* 5. Free surface 1 explicitly; leave surface 2 live to verify disconnect cleanup */
	struct macrdna_display_surface_free_req freq = { .surface_id = aresp.surface_id };
	assert(macrdna_client_call(cli, MACRDNA_OP_DISPLAY_SURFACE_FREE,
				   &freq, sizeof(freq), NULL, 0) == 0);
	assert(atomic_load(&env.active_surfaces) == 1u);

	macrdna_client_close(cli);
	pthread_join(th, NULL);
	assert(atomic_load(&env.active_surfaces) == 0u);

	macrdnad_display_destroy(disp);
	fake_env_close(&env);
	printf("[PASS] surface_alloc_budget_present_and_disconnect\n");
}

/*
 * Freeing a surface does not hand its budget out again while the hardware still holds its
 * backing memory: the driver keeps the memory until its GPU work completes.
 */
static void test_delayed_backing_release_keeps_budget_charged(void)
{
	struct fake_slab_env env;
	fake_env_open(&env);
	struct macrdnad_display *disp = macrdnad_display_create(&g_surf_ops, &env, true);
	assert(disp != NULL);
	macrdnad_display_set_surface_budget(disp, 2ULL << 20);
	struct surf_conn c;
	surf_conn_open(&c, &env, disp, 1, 0);

	struct macrdna_display_surface_alloc_resp a, b, again;
	assert(surf_alloc_mib(c.cli, &a) == 0);
	assert(surf_alloc_mib(c.cli, &b) == 0);
	struct fake_hw_surface *delayed = env.last_surface; /* b */

	/* The GPU still reads b: its memory outlives the free. */
	fake_surface_hold(delayed);
	assert(surf_free(c.cli, b.surface_id) == 0);
	assert(atomic_load(&env.active_surfaces) == 2u);

	assert(surf_alloc_mib(c.cli, &again) == -MACRDNA_LX_ENOSPC);

	/* The memory is finally freed: its budget is available again. */
	fake_surface_unref(delayed);
	assert(atomic_load(&env.active_surfaces) == 1u);
	assert(surf_alloc_mib(c.cli, &again) == 0);

	surf_conn_close(&c);
	macrdnad_display_destroy(disp);
	fake_env_close(&env);
	printf("[PASS] delayed_backing_release_keeps_budget_charged\n");
}

/* Backing memory freed after the display is gone must not touch freed display state. */
static void test_backing_release_after_destroy(void)
{
	struct fake_slab_env env;
	fake_env_open(&env);
	struct macrdnad_display *disp = macrdnad_display_create(&g_surf_ops, &env, true);
	assert(disp != NULL);
	struct surf_conn c;
	surf_conn_open(&c, &env, disp, 1, 0);

	struct macrdna_display_surface_alloc_resp a;
	assert(surf_alloc_mib(c.cli, &a) == 0);
	struct fake_hw_surface *delayed = env.last_surface;
	fake_surface_hold(delayed); /* the driver frees it after the daemon released the display */

	surf_conn_close(&c); /* disconnect releases the display's reference */
	assert(atomic_load(&env.release_calls) == 1u);
	macrdnad_display_destroy(disp);
	assert(atomic_load(&env.active_surfaces) == 1u);

	fake_surface_unref(delayed);
	assert(atomic_load(&env.active_surfaces) == 0u);
	fake_env_close(&env);
	printf("[PASS] backing_release_after_destroy\n");
}

/* A failed hardware allocation gives back the budget it reserved. */
static void test_failed_hw_alloc_refunds_budget(void)
{
	struct fake_slab_env env;
	fake_env_open(&env);
	struct macrdnad_display *disp = macrdnad_display_create(&g_surf_ops, &env, true);
	assert(disp != NULL);
	macrdnad_display_set_surface_budget(disp, 1ULL << 20);
	struct surf_conn c;
	surf_conn_open(&c, &env, disp, 1, 0);

	struct macrdna_display_surface_alloc_resp a;
	atomic_store(&env.fail_next_alloc, true);
	assert(surf_alloc_mib(c.cli, &a) == -MACRDNA_LX_ENOMEM);
	assert(surf_alloc_mib(c.cli, &a) == 0);

	surf_conn_close(&c);
	macrdnad_display_destroy(disp);
	fake_env_close(&env);
	printf("[PASS] failed_hw_alloc_refunds_budget\n");
}

/* A surface the daemon cannot export is released and its budget comes back. */
static void test_failed_extent_export_refunds_budget(void)
{
	struct fake_slab_env env;
	fake_env_open(&env);
	struct macrdnad_display *disp = macrdnad_display_create(&g_surf_ops, &env, true);
	assert(disp != NULL);
	macrdnad_display_set_surface_budget(disp, 1ULL << 20);
	struct surf_conn c;
	surf_conn_open(&c, &env, disp, 1, 0);

	struct macrdna_display_surface_alloc_resp a;
	atomic_store(&env.misreport_next_cpu, true);
	assert(surf_alloc_mib(c.cli, &a) == -MACRDNA_LX_EFAULT);
	assert(atomic_load(&env.release_calls) == 1u);
	assert(atomic_load(&env.active_surfaces) == 0u);
	assert(surf_alloc_mib(c.cli, &a) == 0);

	surf_conn_close(&c);
	macrdnad_display_destroy(disp);
	fake_env_close(&env);
	printf("[PASS] failed_extent_export_refunds_budget\n");
}

/* A request that finds the surface table full leaves no budget charged. */
static void test_full_surface_table_does_not_leak_budget(void)
{
	struct fake_slab_env env;
	fake_env_open(&env);
	struct macrdnad_display *disp = macrdnad_display_create(&g_surf_ops, &env, true);
	assert(disp != NULL);
	/* 64x64 BGRA is one 16 KiB page: the budget has room for one page more than the table. */
	macrdnad_display_set_surface_budget(disp, (uint64_t)(MACRDNA_DISPLAY_MAX_SURFACES + 1u) * 16384ULL);
	struct surf_conn c;
	surf_conn_open(&c, &env, disp, 1, 0);

	struct macrdna_display_surface_alloc_resp s[MACRDNA_DISPLAY_MAX_SURFACES], extra;
	for (uint32_t i = 0; i < MACRDNA_DISPLAY_MAX_SURFACES; i++)
		assert(surf_alloc(c.cli, 64, 64, &s[i]) == 0);
	assert(surf_alloc(c.cli, 64, 64, &extra) == -MACRDNA_LX_ENOSPC);

	/* The freed page and the spare one fit a two-page surface only if nothing leaked. */
	assert(surf_free(c.cli, s[0].surface_id) == 0);
	assert(surf_alloc(c.cli, 64, 128, &extra) == 0);

	surf_conn_close(&c);
	macrdnad_display_destroy(disp);
	fake_env_close(&env);
	printf("[PASS] full_surface_table_does_not_leak_budget\n");
}

/* Surface operations never queue behind a control operation stuck in the driver. */
static void test_surface_ops_do_not_wait_for_control_ops(void)
{
	struct fake_slab_env env;
	fake_env_open(&env);
	struct macrdnad_display *disp = macrdnad_display_create(&g_surf_ops, &env, true);
	assert(disp != NULL);
	struct surf_conn ctrl, surf;
	surf_conn_open(&ctrl, &env, disp, 1, 0);
	surf_conn_open(&surf, &env, disp, 2, 0);

	struct macrdna_display_surface_alloc_resp s, other;
	assert(surf_alloc_mib(surf.cli, &s) == 0);

	/* A mode set (modelled by STATUS) sits in the driver holding the control lock. */
	gate_close(&env.status_gate);
	struct async_call stuck = { .cli = ctrl.cli };
	async_start(&stuck, async_ctrl_status);
	assert(gate_wait_entered(&env.status_gate, 1u, CALL_TIMEOUT_MS));

	assert(surf_present(surf.cli, s.surface_id) == 0);
	assert(surf_alloc_mib(surf.cli, &other) == 0);
	assert(surf_free(surf.cli, other.surface_id) == 0);
	assert(surf_free(surf.cli, s.surface_id) == 0);

	gate_open(&env.status_gate);
	assert(async_join(&stuck) == 0);

	surf_conn_close(&ctrl);
	surf_conn_close(&surf);
	macrdnad_display_destroy(disp);
	fake_env_close(&env);
	printf("[PASS] surface_ops_do_not_wait_for_control_ops\n");
}

/* A slow hardware allocation does not hold up presents of other surfaces. */
static void test_present_not_blocked_by_slow_surface_alloc(void)
{
	struct fake_slab_env env;
	fake_env_open(&env);
	struct macrdnad_display *disp = macrdnad_display_create(&g_surf_ops, &env, true);
	assert(disp != NULL);
	struct surf_conn alloc_conn, present_conn;
	surf_conn_open(&alloc_conn, &env, disp, 1, 0);
	surf_conn_open(&present_conn, &env, disp, 2, 0);

	struct macrdna_display_surface_alloc_resp s;
	assert(surf_alloc_mib(present_conn.cli, &s) == 0);

	gate_close(&env.alloc_gate);
	struct async_call slow = { .cli = alloc_conn.cli };
	async_start(&slow, async_alloc_mib);
	/* One arrival came from the first allocation above; the second is the slow one. */
	assert(gate_wait_entered(&env.alloc_gate, 2u, CALL_TIMEOUT_MS));

	assert(surf_present(present_conn.cli, s.surface_id) == 0);

	gate_open(&env.alloc_gate);
	assert(async_join(&slow) == 0);

	surf_conn_close(&alloc_conn);
	surf_conn_close(&present_conn);
	macrdnad_display_destroy(disp);
	fake_env_close(&env);
	printf("[PASS] present_not_blocked_by_slow_surface_alloc\n");
}

/* Releasing a surface waits for the present still running on it. */
static void test_cleanup_waits_for_inflight_present(void)
{
	struct fake_slab_env env;
	fake_env_open(&env);
	struct macrdnad_display *disp = macrdnad_display_create(&g_surf_ops, &env, true);
	assert(disp != NULL);
	struct surf_conn c;
	surf_conn_open(&c, &env, disp, 1, 0);

	struct macrdna_display_surface_alloc_resp s;
	assert(surf_alloc_mib(c.cli, &s) == 0);

	gate_close(&env.present_gate);
	struct async_call present = { .cli = c.cli, .surface_id = s.surface_id };
	async_start(&present, async_present);
	assert(gate_wait_entered(&env.present_gate, 1u, CALL_TIMEOUT_MS));

	struct async_call cleanup = { .disp = disp, .owner = &c.sc.owner_id };
	async_start(&cleanup, async_cleanup_owner);
	usleep(50 * 1000); /* the cleanup has every chance to release the surface early */
	assert(atomic_load(&env.release_calls) == 0u);

	gate_open(&env.present_gate);
	assert(async_join(&present) == 0);
	assert(async_join(&cleanup) == 0);
	assert(atomic_load(&env.release_calls) == 1u);
	assert(atomic_load(&env.release_tick) > atomic_load(&env.present_done_tick));

	surf_conn_close(&c);
	macrdnad_display_destroy(disp);
	fake_env_close(&env);
	printf("[PASS] cleanup_waits_for_inflight_present\n");
}

/* A request without an owner tag is invalid and never reaches the hardware. */
static void test_null_owner_tag_is_rejected(void)
{
	struct fake_slab_env env;
	fake_env_open(&env);
	struct macrdnad_display *disp = macrdnad_display_create(&g_surf_ops, &env, true);
	assert(disp != NULL);
	struct surf_conn owner, anon;
	surf_conn_open(&owner, &env, disp, 1, 0);
	surf_conn_open(&anon, &env, disp, 2, CONN_NULL_OWNER);

	struct macrdna_display_surface_alloc_resp s, none;
	assert(surf_alloc_mib(owner.cli, &s) == 0);
	assert(atomic_load(&env.alloc_calls) == 1u);

	assert(surf_alloc_mib(anon.cli, &none) == -MACRDNA_LX_EINVAL);
	assert(atomic_load(&env.alloc_calls) == 1u);
	assert(surf_free(anon.cli, s.surface_id) == -MACRDNA_LX_EINVAL);
	assert(surf_present(anon.cli, s.surface_id) == -MACRDNA_LX_EINVAL);

	/* The owner's surface is untouched. */
	assert(surf_present(owner.cli, s.surface_id) == 0);
	assert(surf_free(owner.cli, s.surface_id) == 0);

	surf_conn_close(&owner);
	surf_conn_close(&anon);
	macrdnad_display_destroy(disp);
	fake_env_close(&env);
	printf("[PASS] null_owner_tag_is_rejected\n");
}

/* A connection reaches only its own surfaces, and its disconnect releases only those. */
static void test_surfaces_belong_to_their_owner(void)
{
	struct fake_slab_env env;
	fake_env_open(&env);
	struct macrdnad_display *disp = macrdnad_display_create(&g_surf_ops, &env, true);
	assert(disp != NULL);
	struct surf_conn a, b;
	surf_conn_open(&a, &env, disp, 1, 0);
	surf_conn_open(&b, &env, disp, 2, 0);

	struct macrdna_display_surface_alloc_resp sa, sb;
	assert(surf_alloc_mib(a.cli, &sa) == 0);
	assert(surf_alloc_mib(b.cli, &sb) == 0);
	assert(sa.surface_id != sb.surface_id);

	assert(surf_present(b.cli, sa.surface_id) == -MACRDNA_LX_ENOENT);
	assert(surf_free(b.cli, sa.surface_id) == -MACRDNA_LX_ENOENT);
	assert(surf_present(a.cli, sb.surface_id) == -MACRDNA_LX_ENOENT);
	assert(surf_free(a.cli, sb.surface_id) == -MACRDNA_LX_ENOENT);
	assert(atomic_load(&env.active_surfaces) == 2u);

	surf_conn_close(&a);
	assert(atomic_load(&env.active_surfaces) == 1u);
	assert(surf_present(b.cli, sb.surface_id) == 0);
	assert(surf_free(b.cli, sb.surface_id) == 0);
	assert(atomic_load(&env.active_surfaces) == 0u);

	surf_conn_close(&b);
	macrdnad_display_destroy(disp);
	fake_env_close(&env);
	printf("[PASS] surfaces_belong_to_their_owner\n");
}

/* After the 32-bit id counter wraps, a new surface never takes the id of a live one. */
static void test_surface_id_wrap_skips_live_ids(void)
{
	struct fake_slab_env env;
	fake_env_open(&env);
	struct macrdnad_display *disp = macrdnad_display_create(&g_surf_ops, &env, true);
	assert(disp != NULL);
	struct surf_conn c;
	surf_conn_open(&c, &env, disp, 1, 0);

	struct macrdna_display_surface_alloc_resp live, last, wrapped;
	assert(surf_alloc(c.cli, 64, 64, &live) == 0);
	assert(live.surface_id == 1u);

	set_next_surface_id(disp, UINT32_MAX);
	assert(surf_alloc(c.cli, 64, 64, &last) == 0);
	assert(last.surface_id == UINT32_MAX);

	/* 0 is never an id and 1 is still live. */
	assert(surf_alloc(c.cli, 64, 64, &wrapped) == 0);
	assert(wrapped.surface_id == 2u);

	/* Each id still names its own surface. */
	assert(surf_free(c.cli, live.surface_id) == 0);
	assert(atomic_load(&env.active_surfaces) == 2u);
	assert(surf_present(c.cli, live.surface_id) == -MACRDNA_LX_ENOENT);
	assert(surf_present(c.cli, last.surface_id) == 0);
	assert(surf_present(c.cli, wrapped.surface_id) == 0);

	surf_conn_close(&c);
	macrdnad_display_destroy(disp);
	fake_env_close(&env);
	printf("[PASS] surface_id_wrap_skips_live_ids\n");
}

/* The display output stops first: its worker holds the surfaces it scans out. */
static void test_destroy_stops_display_before_releasing_surfaces(void)
{
	struct fake_slab_env env;
	fake_env_open(&env);
	struct macrdnad_display *disp = macrdnad_display_create(&g_surf_ops, &env, true);
	assert(disp != NULL);
	struct surf_conn c;
	surf_conn_open(&c, &env, disp, 1, CONN_KEEP_ON_DISCONNECT);

	struct macrdna_display_surface_alloc_resp s;
	assert(surf_alloc_mib(c.cli, &s) == 0);
	surf_conn_close(&c);
	assert(atomic_load(&env.release_calls) == 0u);

	macrdnad_display_destroy(disp);
	assert(atomic_load(&env.stop_calls) == 1u);
	assert(atomic_load(&env.release_calls) == 1u);
	assert(atomic_load(&env.stop_tick) < atomic_load(&env.release_tick));

	fake_env_close(&env);
	printf("[PASS] destroy_stops_display_before_releasing_surfaces\n");
}

struct test_case {
	const char *name;
	void      (*run)(void);
};

static const struct test_case k_tests[] = {
	{ "surface_alloc_budget_present_and_disconnect",
	  test_surface_alloc_budget_present_and_disconnect },
	{ "delayed_backing_release_keeps_budget_charged",
	  test_delayed_backing_release_keeps_budget_charged },
	{ "backing_release_after_destroy", test_backing_release_after_destroy },
	{ "failed_hw_alloc_refunds_budget", test_failed_hw_alloc_refunds_budget },
	{ "failed_extent_export_refunds_budget", test_failed_extent_export_refunds_budget },
	{ "full_surface_table_does_not_leak_budget", test_full_surface_table_does_not_leak_budget },
	{ "surface_ops_do_not_wait_for_control_ops", test_surface_ops_do_not_wait_for_control_ops },
	{ "present_not_blocked_by_slow_surface_alloc",
	  test_present_not_blocked_by_slow_surface_alloc },
	{ "cleanup_waits_for_inflight_present", test_cleanup_waits_for_inflight_present },
	{ "null_owner_tag_is_rejected", test_null_owner_tag_is_rejected },
	{ "surfaces_belong_to_their_owner", test_surfaces_belong_to_their_owner },
	{ "surface_id_wrap_skips_live_ids", test_surface_id_wrap_skips_live_ids },
	{ "destroy_stops_display_before_releasing_surfaces",
	  test_destroy_stops_display_before_releasing_surfaces },
};

int main(int argc, char **argv)
{
	const char *filter = argc > 1 ? argv[1] : NULL;
	size_t ran = 0;

	for (size_t i = 0; i < sizeof(k_tests) / sizeof(k_tests[0]); i++) {
		if (filter && !strstr(k_tests[i].name, filter))
			continue;
		k_tests[i].run();
		ran++;
	}
	if (ran == 0) {
		fprintf(stderr, "no test matches '%s'\n", filter);
		return 2;
	}
	printf("ALL MACRDNA DISPLAY SURFACE SUITES PASSED (%zu/%zu)\n", ran,
	       sizeof(k_tests) / sizeof(k_tests[0]));
	return 0;
}
