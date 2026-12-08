/*
 * Offline ASan/UBSan test suite for Wire v2 display surface staging ops
 * (MACRDNA_OP_DISPLAY_SURFACE_ALLOC 0x22, FREE 0x23, PRESENT 0x24):
 * Slab Bundle SCM_RIGHTS delivery, budget enforcement, rect/move bounds
 * checks, and automatic owner teardown on peer disconnect.
 */
#include "macrdna_slab_pool.h"
#include "macrdna_wire.h"
#include "macrdnad_display.h"

#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

struct fake_slab_env {
	struct macrdna_slab_pool *pool;
	uint64_t                  next_iova;
	uint32_t                  active_surfaces;
	uint32_t                  present_calls;
	uint32_t                  last_rect_count;
	uint32_t                  last_move_count;
};

static int test_alloc_slab(void *ctx, size_t requested_bytes, struct macrdna_slab_backing *out)
{
	struct fake_slab_env *env = (struct fake_slab_env *)ctx;
	char name[64];
	static unsigned seq = 0;
	snprintf(name, sizeof(name), "/macrdna_dsurf_%d_%u", (int)getpid(), ++seq);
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

struct fake_hw_surface {
	struct fake_slab_env *env;
	void                 *cpu_addr;
};

static int fake_surface_alloc(void *hw_ctx, uint32_t w, uint32_t h, uint32_t stride,
			      uint64_t aligned_size, void **cpu_out, void **hw_surface_out)
{
	(void)w;
	(void)h;
	(void)stride;
	struct fake_slab_env *env = (struct fake_slab_env *)hw_ctx;
	void *cpu = NULL;
	uint64_t iova = 0;
	int r = macrdna_slab_pool_alloc(env->pool, (size_t)aligned_size, &cpu, &iova);
	if (r != 0)
		return -MACRDNA_LX_ENOMEM;
	struct fake_hw_surface *hs = (struct fake_hw_surface *)calloc(1, sizeof(*hs));
	assert(hs != NULL);
	hs->env = env;
	hs->cpu_addr = cpu;
	env->active_surfaces++;
	*cpu_out = cpu;
	*hw_surface_out = hs;
	return 0;
}

static void fake_surface_release(void *hw_ctx, void *hw_surface)
{
	(void)hw_ctx;
	struct fake_hw_surface *hs = (struct fake_hw_surface *)hw_surface;
	if (!hs)
		return;
	assert(macrdna_slab_pool_free(hs->env->pool, hs->cpu_addr) == 0);
	hs->env->active_surfaces--;
	free(hs);
}

static int fake_surface_present(void *hw_ctx, void *hw_surface,
				const struct macrdna_display_rect_wire *rects, uint32_t rect_count,
				const struct macrdna_display_move_wire *moves, uint32_t move_count,
				uint64_t capture_ns,
				struct macrdna_display_stats_wire *stats_out)
{
	(void)hw_surface;
	(void)rects;
	(void)moves;
	(void)capture_ns;
	struct fake_slab_env *env = (struct fake_slab_env *)hw_ctx;
	env->present_calls++;
	env->last_rect_count = rect_count;
	env->last_move_count = move_count;
	stats_out->version = 3;
	stats_out->frames_received = env->present_calls;
	stats_out->frames_flipped  = env->present_calls;
	return 0;
}

static const struct macrdnad_display_ops g_surf_ops = {
	.surface_alloc   = fake_surface_alloc,
	.surface_release = fake_surface_release,
	.surface_present = fake_surface_present,
};

struct srv_ctx {
	int                      fd;
	struct macrdnad_display *disp;
	struct macrdna_slab_ops  slab_ops;
	int                      owner_id;
};

static void on_req(struct macrdna_peer *peer, const struct macrdna_msg_hdr *hdr,
		   const uint8_t *payload, void *user_ctx)
{
	struct srv_ctx *sc = (struct srv_ctx *)user_ctx;
	switch (hdr->op) {
	case MACRDNA_OP_DISPLAY_SURFACE_ALLOC:
		macrdnad_display_handle_surface_alloc(sc->disp, &sc->slab_ops, peer,
						      &sc->owner_id, hdr->req_id,
						      payload, hdr->payload_len);
		return;
	case MACRDNA_OP_DISPLAY_SURFACE_FREE:
		macrdnad_display_handle_surface_free(sc->disp, peer, &sc->owner_id,
						     hdr->req_id, payload, hdr->payload_len);
		return;
	case MACRDNA_OP_DISPLAY_PRESENT:
		macrdnad_display_handle_present(sc->disp, peer, &sc->owner_id,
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

static void test_surface_alloc_budget_present_and_disconnect(void)
{
	struct fake_slab_env env = { .next_iova = 0x10000000ULL };
	struct macrdna_slab_pool_config pcfg = {
		.initial_slabs   = 2,
		.max_slabs       = 4,
		.slab_size_bytes = 2ULL << 20, /* 2 MiB slabs */
		.page_size       = 16384ULL,
	};
	struct macrdna_slab_allocator_ops aops = {
		.ctx        = &env,
		.alloc_slab = test_alloc_slab,
	};
	assert(macrdna_slab_pool_create(&pcfg, &aops, &env.pool) == 0);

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
	assert(env.active_surfaces == 1u);

	macrdna_client_close(cli);
	pthread_join(th, NULL);
	assert(env.active_surfaces == 0u);

	struct macrdna_slab_pool_stats pstats_after;
	macrdna_slab_pool_get_stats(env.pool, &pstats_after);
	assert(pstats_after.used_bytes == 0u);

	macrdnad_display_destroy(disp);
	macrdna_slab_pool_destroy(env.pool);
	printf("[PASS] surface_alloc_budget_present_and_disconnect\n");
}

int main(void)
{
	test_surface_alloc_budget_present_and_disconnect();
	printf("ALL MACRDNA DISPLAY SURFACE SUITES PASSED (1/1)\n");
	return 0;
}
