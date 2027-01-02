/*
 * Offline ASan/UBSan test suite for Wire v2 display/scanout ops (0x20-0x21)
 * and the macrdnad_display daemon dispatcher.
 */
#include "macrdna_wire.h"
#include "macrdnad_display.h"

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

struct fake_hw {
	pthread_mutex_t lock;
	pthread_cond_t cv;
	bool block_scanout;
	bool scanout_entered;
	bool allow_scanout_exit;
	uint32_t stop_calls;
	uint32_t attach_calls;
	uint32_t output_on_w;
	uint32_t output_on_h;
	uint32_t output_on_hz;
	char output_on_conn[32];
	uint32_t last_pattern;
	char last_pattern_conn[32];
	uint64_t scanout_calls;
	void *watch_lx; /* count scanout calls made for this client */
	uint64_t watch_lx_calls;
	uint32_t output_on_calls;

	/*
	 * Cold display driver: until probe() runs, DP-1 reports connector status
	 * "unknown" with no modes, like a connector that was never detected.
	 */
	bool cold_until_probed;
	bool probed;
	uint32_t probe_calls;
	int probe_rc; /* non-zero: probe() fails with this error */

	/* When set, replaces the default DP-1 mode list. */
	const struct macrdna_display_mode_wire *modes;
	uint32_t mode_count;
};

static int fake_status(void *ctx, struct macrdna_display_report_wire *out)
{
	(void)ctx;
	out->version = 1;
	out->connectors = 2;
	out->crtcs = 4;
	out->hotplug_epoch = 7;
	snprintf(out->connector[0].name, sizeof(out->connector[0].name), "HDMI-A-1");
	out->connector[0].id = 101;
	out->connector[0].status = 2; /* disconnected */
	snprintf(out->connector[1].name, sizeof(out->connector[1].name), "DP-1");
	out->connector[1].id = 102;
	out->connector[1].status = 1; /* connected */
	out->connector[1].preferred_width = 3840;
	out->connector[1].preferred_height = 2160;
	out->connector[1].preferred_refresh = 60;
	return 0;
}

static int fake_probe(void *ctx, struct macrdna_display_report_wire *out)
{
	struct fake_hw *hw = (struct fake_hw *)ctx;
	hw->probe_calls++;
	if (hw->probe_rc != 0)
		return hw->probe_rc;
	hw->probed = true;
	return fake_status(ctx, out);
}

static int fake_modes(void *ctx, const char *connector, struct macrdna_display_modes_wire *out)
{
	struct fake_hw *hw = (struct fake_hw *)ctx;
	if (!connector || strcmp(connector, "DP-1") != 0)
		return -MACRDNA_LX_ENOENT;
	out->version = 1;
	if (hw->cold_until_probed && !hw->probed) {
		out->status = 3; /* unknown: not detected yet */
		return 0;
	}
	out->status = 1;
	out->width_mm = 700;
	out->height_mm = 390;
	if (hw->modes) {
		out->count = hw->mode_count;
		out->total = hw->mode_count;
		memcpy(out->mode, hw->modes, hw->mode_count * sizeof(out->mode[0]));
		return 0;
	}
	out->count = 2;
	out->total = 2;
	out->mode[0].width = 2560;
	out->mode[0].height = 1440;
	out->mode[0].refresh_mhz = 144000;
	out->mode[0].flags = 0;
	out->mode[1].width = 3840;
	out->mode[1].height = 2160;
	out->mode[1].refresh_mhz = 60000;
	out->mode[1].flags = MACRDNA_DISPLAY_MODE_PREFERRED;
	return 0;
}

static int fake_monitor(void *ctx, const char *connector, struct macrdna_display_monitor_wire *out)
{
	struct fake_hw *hw = (struct fake_hw *)ctx;
	if (!connector || strcmp(connector, "DP-1") != 0)
		return -MACRDNA_LX_ENOENT;
	if (hw->cold_until_probed && !hw->probed) {
		out->status = 3; /* unknown: not detected yet */
		return 0;
	}
	out->status = 1;
	out->width_mm = 700;
	out->height_mm = 390;
	snprintf(out->name, sizeof(out->name), "TEST4K");
	return 0;
}

static int fake_output_on(void *ctx, const char *connector, uint32_t w, uint32_t h, uint32_t hz,
                          struct macrdna_display_report_wire *out)
{
	struct fake_hw *hw = (struct fake_hw *)ctx;
	hw->output_on_calls++;
	hw->output_on_w = w;
	hw->output_on_h = h;
	hw->output_on_hz = hz;
	snprintf(hw->output_on_conn, sizeof(hw->output_on_conn), "%s", connector ? connector : "");
	(void)fake_status(ctx, out);
	out->showing = 1;
	out->pattern = 0xffu;
	out->connector[1].lit = 1;
	out->connector[1].lit_width = w;
	out->connector[1].lit_height = h;
	out->connector[1].lit_refresh = hz / 1000u;
	return 0;
}

static int fake_output_off(void *ctx, struct macrdna_display_report_wire *out)
{
	(void)fake_status(ctx, out);
	out->showing = 0;
	return 0;
}

static int fake_show_pattern(void *ctx, const char *connector, uint32_t pattern,
                             struct macrdna_display_report_wire *out)
{
	struct fake_hw *hw = (struct fake_hw *)ctx;
	hw->last_pattern = pattern;
	snprintf(hw->last_pattern_conn, sizeof(hw->last_pattern_conn), "%s",
	         connector ? connector : "<auto>");
	(void)fake_status(ctx, out);
	out->showing = 1;
	out->pattern = pattern;
	return 0;
}

static int fake_stats(void *ctx, struct macrdna_display_stats_wire *out)
{
	(void)ctx;
	out->version = 3;
	out->engines = 2;
	out->frames_received = 42;
	out->frames_flipped = 41;
	return 0;
}

static void fake_stop(void *ctx)
{
	struct fake_hw *hw = (struct fake_hw *)ctx;
	hw->stop_calls++;
}

static void fake_attach(void *ctx, void *lx)
{
	struct fake_hw *hw = (struct fake_hw *)ctx;
	(void)lx;
	hw->attach_calls++;
}

static int fake_scanout(void *ctx, void *lx, const struct macrdna_lx_scanout_req *req,
                        struct macrdna_lx_scanout_state *state)
{
	struct fake_hw *hw = (struct fake_hw *)ctx;
	pthread_mutex_lock(&hw->lock);
	hw->scanout_calls++;
	if (lx == hw->watch_lx)
		hw->watch_lx_calls++;
	if (hw->block_scanout) {
		hw->scanout_entered = true;
		pthread_cond_broadcast(&hw->cv);
		while (!hw->allow_scanout_exit)
			pthread_cond_wait(&hw->cv, &hw->lock);
	}
	pthread_mutex_unlock(&hw->lock);

	state->version = 1;
	state->output = 1;
	state->attached = 1;
	state->width = 3840;
	state->height = 2160;
	state->refresh_mhz = 60000;
	state->layer = req->layer ? req->layer : 1;
	state->presents = hw->scanout_calls;
	snprintf(state->connector, sizeof(state->connector), "DP-1");
	return (req->op == 99u) ? -MACRDNA_LX_EINVAL : 0;
}

static const struct macrdnad_display_ops g_fake_ops = {
	.status = fake_status,
	.probe = fake_probe,
	.modes = fake_modes,
	.monitor = fake_monitor,
	.output_on = fake_output_on,
	.output_off = fake_output_off,
	.show_pattern = fake_show_pattern,
	.stats = fake_stats,
	.stop = fake_stop,
	.attach_client = fake_attach,
	.scanout = fake_scanout,
};

struct server_ctx {
	int fd;
	struct macrdnad_display *disp;
	void *fake_lx;
	atomic_uint scanout_dispatched; /* LX_SCANOUT requests handed to the display */
	atomic_uint drained;            /* disconnect drains that returned */
	atomic_bool display_gone;       /* display destroyed before this peer left */
};

static void on_req(struct macrdna_peer *peer, const struct macrdna_msg_hdr *hdr,
                   const uint8_t *payload, void *user_ctx)
{
	struct server_ctx *sc = (struct server_ctx *)user_ctx;
	if (hdr->op == MACRDNA_OP_DISPLAY_CTRL) {
		macrdnad_display_handle_ctrl(sc->disp, peer, hdr->req_id, payload,
		                             hdr->payload_len);
	} else if (hdr->op == MACRDNA_OP_LX_SCANOUT) {
		macrdnad_display_handle_scanout(sc->disp, peer, sc->fake_lx, hdr->req_id, payload,
		                                hdr->payload_len);
		atomic_fetch_add(&sc->scanout_dispatched, 1u);
	} else {
		(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, -MACRDNA_LX_ENOTTY,
		                                NULL, 0);
	}
}

static void on_disc(struct macrdna_peer *peer, int32_t reason, void *user_ctx)
{
	(void)peer;
	(void)reason;
	struct server_ctx *sc = (struct server_ctx *)user_ctx;
	if (!atomic_load(&sc->display_gone))
		macrdnad_display_drain_client(sc->disp, sc->fake_lx);
	atomic_fetch_add(&sc->drained, 1u);
}

static void *server_main(void *arg)
{
	struct server_ctx *sc = (struct server_ctx *)arg;
	struct macrdna_peer_callbacks cb = {
		.on_request = on_req,
		.on_disconnect = on_disc,
	};
	(void)macrdna_peer_serve(sc->fd, NULL, &cb, sc);
	return NULL;
}

static void test_disabled_returns_enodev(void)
{
	struct fake_hw hw;
	memset(&hw, 0, sizeof(hw));
	pthread_mutex_init(&hw.lock, NULL);
	pthread_cond_init(&hw.cv, NULL);

	struct macrdnad_display *disp = macrdnad_display_create(&g_fake_ops, &hw, false);
	assert(disp != NULL);
	assert(!macrdnad_display_is_enabled(disp));
	int dummy_lx = 1;
	macrdnad_display_attach_client(disp, &dummy_lx);
	assert(hw.attach_calls == 0);

	int sv[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	struct server_ctx sc = {.fd = sv[0], .disp = disp, .fake_lx = &dummy_lx};
	pthread_t th;
	assert(pthread_create(&th, NULL, server_main, &sc) == 0);

	struct macrdna_client_opts opts = {
		.adopted_fd = sv[1],
		.flags = MACRDNA_CLIENT_ADOPT_FD,
		.timeout_ms = 2000,
	};
	struct macrdna_client *cli = NULL;
	assert(macrdna_client_open(&opts, &cli) == 0);

	struct macrdna_display_ctrl_req creq = {.subop = MACRDNA_DISP_STATUS};
	struct macrdna_display_ctrl_resp cresp = {0};
	assert(macrdna_client_call(cli, MACRDNA_OP_DISPLAY_CTRL, &creq, sizeof(creq), &cresp,
	                           sizeof(cresp)) == -MACRDNA_LX_ENODEV);

	struct macrdna_lx_scanout_req sreq = {.version = 1, .op = 5};
	struct macrdna_lx_scanout_resp sresp = {0};
	assert(macrdna_client_call(cli, MACRDNA_OP_LX_SCANOUT, &sreq, sizeof(sreq), &sresp,
	                           sizeof(sresp)) == -MACRDNA_LX_ENODEV);

	macrdna_client_close(cli);
	pthread_join(th, NULL);
	macrdnad_display_destroy(disp);
	assert(hw.stop_calls == 0);
	pthread_cond_destroy(&hw.cv);
	pthread_mutex_destroy(&hw.lock);
	printf("[PASS] disabled_returns_enodev\n");
}

static void test_enabled_ctrl_and_scanout(void)
{
	struct fake_hw hw;
	memset(&hw, 0, sizeof(hw));
	pthread_mutex_init(&hw.lock, NULL);
	pthread_cond_init(&hw.cv, NULL);

	struct macrdnad_display *disp = macrdnad_display_create(&g_fake_ops, &hw, true);
	assert(disp != NULL);
	assert(macrdnad_display_is_enabled(disp));
	int dummy_lx = 2;
	macrdnad_display_attach_client(disp, &dummy_lx);
	assert(hw.attach_calls == 1);

	int sv[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	struct server_ctx sc = {.fd = sv[0], .disp = disp, .fake_lx = &dummy_lx};
	pthread_t th;
	assert(pthread_create(&th, NULL, server_main, &sc) == 0);

	struct macrdna_client_opts opts = {
		.adopted_fd = sv[1],
		.flags = MACRDNA_CLIENT_ADOPT_FD,
		.timeout_ms = 2000,
	};
	struct macrdna_client *cli = NULL;
	assert(macrdna_client_open(&opts, &cli) == 0);

	/* 1. STATUS + PROBE */
	struct macrdna_display_ctrl_req creq = {.subop = MACRDNA_DISP_PROBE};
	struct macrdna_display_ctrl_resp cresp = {0};
	assert(macrdna_client_call(cli, MACRDNA_OP_DISPLAY_CTRL, &creq, sizeof(creq), &cresp,
	                           sizeof(cresp)) == 0);
	assert(cresp.u.report.connectors == 2);
	assert(strcmp(cresp.u.report.connector[1].name, "DP-1") == 0);

	/* 2. MODES with "auto" connector resolution */
	memset(&creq, 0, sizeof(creq));
	creq.subop = MACRDNA_DISP_MODES;
	snprintf(creq.connector, sizeof(creq.connector), "auto");
	assert(macrdna_client_call(cli, MACRDNA_OP_DISPLAY_CTRL, &creq, sizeof(creq), &cresp,
	                           sizeof(cresp)) == 0);
	assert(cresp.u.modes.count == 2);
	assert(cresp.u.modes.mode[1].width == 3840);

	/* 3. MONITOR */
	memset(&creq, 0, sizeof(creq));
	creq.subop = MACRDNA_DISP_MONITOR;
	assert(macrdna_client_call(cli, MACRDNA_OP_DISPLAY_CTRL, &creq, sizeof(creq), &cresp,
	                           sizeof(cresp)) == 0);
	assert(strcmp(cresp.u.monitor.name, "TEST4K") == 0);

	/* 4. OUTPUT_ON auto with preferred mode resolution */
	memset(&creq, 0, sizeof(creq));
	creq.subop = MACRDNA_DISP_OUTPUT_ON;
	snprintf(creq.connector, sizeof(creq.connector), "auto");
	assert(macrdna_client_call(cli, MACRDNA_OP_DISPLAY_CTRL, &creq, sizeof(creq), &cresp,
	                           sizeof(cresp)) == 0);
	assert(strcmp(hw.output_on_conn, "DP-1") == 0);
	assert(hw.output_on_w == 3840 && hw.output_on_h == 2160 && hw.output_on_hz == 60000);

	/* 5. SHOW_PATTERN + invalid pattern rejection */
	memset(&creq, 0, sizeof(creq));
	creq.subop = MACRDNA_DISP_SHOW_PATTERN;
	creq.pattern = 2;
	assert(macrdna_client_call(cli, MACRDNA_OP_DISPLAY_CTRL, &creq, sizeof(creq), &cresp,
	                           sizeof(cresp)) == 0);
	assert(hw.last_pattern == 2 && strcmp(hw.last_pattern_conn, "<auto>") == 0);

	creq.pattern = 9;
	assert(macrdna_client_call(cli, MACRDNA_OP_DISPLAY_CTRL, &creq, sizeof(creq), &cresp,
	                           sizeof(cresp)) == -MACRDNA_LX_EINVAL);

	/* 6. STATS & OUTPUT_OFF */
	memset(&creq, 0, sizeof(creq));
	creq.subop = MACRDNA_DISP_STATS;
	assert(macrdna_client_call(cli, MACRDNA_OP_DISPLAY_CTRL, &creq, sizeof(creq), &cresp,
	                           sizeof(cresp)) == 0);
	assert(cresp.u.stats.frames_flipped == 41);

	memset(&creq, 0, sizeof(creq));
	creq.subop = MACRDNA_DISP_OUTPUT_OFF;
	assert(macrdna_client_call(cli, MACRDNA_OP_DISPLAY_CTRL, &creq, sizeof(creq), &cresp,
	                           sizeof(cresp)) == 0);

	/* 7. Truncated payload rejected */
	uint8_t tiny[4] = {0};
	assert(macrdna_client_call(cli, MACRDNA_OP_DISPLAY_CTRL, tiny, sizeof(tiny), &cresp,
	                           sizeof(cresp)) == -MACRDNA_LX_EINVAL);

	/* 8. Async LX_SCANOUT success + driver error propagation */
	struct macrdna_lx_scanout_req sreq = {.version = 1, .op = 3, .layer = 1};
	struct macrdna_lx_scanout_resp sresp = {0};
	assert(macrdna_client_call(cli, MACRDNA_OP_LX_SCANOUT, &sreq, sizeof(sreq), &sresp,
	                           sizeof(sresp)) == 0);
	assert(sresp.driver_result == 0);
	assert(sresp.state.width == 3840 && strcmp(sresp.state.connector, "DP-1") == 0);

	sreq.op = 99u;
	assert(macrdna_client_call(cli, MACRDNA_OP_LX_SCANOUT, &sreq, sizeof(sreq), &sresp,
	                           sizeof(sresp)) == 0);
	assert(sresp.driver_result == -MACRDNA_LX_EINVAL);

	macrdna_client_close(cli);
	pthread_join(th, NULL);
	macrdnad_display_destroy(disp);
	assert(hw.stop_calls == 1);
	pthread_cond_destroy(&hw.cv);
	pthread_mutex_destroy(&hw.lock);
	printf("[PASS] enabled_ctrl_and_scanout\n");
}

struct blocked_scanout_args {
	struct macrdna_client *cli;
	int32_t rc;
};

static void *blocked_scanout_caller(void *arg)
{
	struct blocked_scanout_args *a = (struct blocked_scanout_args *)arg;
	struct macrdna_lx_scanout_req sreq = {.version = 1, .op = 3, .layer = 1};
	struct macrdna_lx_scanout_resp sresp = {0};
	a->rc = macrdna_client_call(a->cli, MACRDNA_OP_LX_SCANOUT, &sreq, sizeof(sreq), &sresp,
	                            sizeof(sresp));
	return NULL;
}

static void test_disconnect_drains_inflight_scanout(void)
{
	struct fake_hw hw;
	memset(&hw, 0, sizeof(hw));
	pthread_mutex_init(&hw.lock, NULL);
	pthread_cond_init(&hw.cv, NULL);
	hw.block_scanout = true;

	struct macrdnad_display *disp = macrdnad_display_create(&g_fake_ops, &hw, true);
	assert(disp != NULL);

	int sv[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	int dummy_lx = 3;
	struct server_ctx sc = {.fd = sv[0], .disp = disp, .fake_lx = &dummy_lx};
	pthread_t srv_th;
	assert(pthread_create(&srv_th, NULL, server_main, &sc) == 0);

	struct macrdna_client_opts opts = {
		.adopted_fd = sv[1],
		.flags = MACRDNA_CLIENT_ADOPT_FD,
		.timeout_ms = 5000,
	};
	struct macrdna_client *cli = NULL;
	assert(macrdna_client_open(&opts, &cli) == 0);

	struct blocked_scanout_args call = {.cli = cli, .rc = 0};
	pthread_t cli_th;
	assert(pthread_create(&cli_th, NULL, blocked_scanout_caller, &call) == 0);

	/* Wait until the scanout worker is actively executing inside fake_scanout */
	pthread_mutex_lock(&hw.lock);
	while (!hw.scanout_entered)
		pthread_cond_wait(&hw.cv, &hw.lock);
	pthread_mutex_unlock(&hw.lock);

	/* Close client while scanout is still blocked; verify on_disconnect drains cleanly */
	macrdna_client_close(cli);
	pthread_join(cli_th, NULL);
	assert(call.rc == -MACRDNA_LX_ENODEV);

	/* Release blocked scanout so server's drain completes with zero UAF under ASan */
	pthread_mutex_lock(&hw.lock);
	hw.allow_scanout_exit = true;
	pthread_cond_broadcast(&hw.cv);
	pthread_mutex_unlock(&hw.lock);

	pthread_join(srv_th, NULL);
	macrdnad_display_destroy(disp);
	pthread_cond_destroy(&hw.cv);
	pthread_mutex_destroy(&hw.lock);
	printf("[PASS] disconnect_drains_inflight_scanout\n");
}

/* ------------------------------------------------------------------------- */
/* Shared fixtures                                                           */
/* ------------------------------------------------------------------------- */

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

/* Most LX_SCANOUT jobs (queued plus running) the daemon admits from one client. */
#define SCANOUT_QUEUE_LIMIT 16u

static void fake_hw_init(struct fake_hw *hw)
{
	memset(hw, 0, sizeof(*hw));
	pthread_mutex_init(&hw->lock, NULL);
	pthread_cond_init(&hw->cv, NULL);
}

static void fake_hw_fini(struct fake_hw *hw)
{
	pthread_cond_destroy(&hw->cv);
	pthread_mutex_destroy(&hw->lock);
}

static uint64_t hw_scanout_calls(struct fake_hw *hw)
{
	pthread_mutex_lock(&hw->lock);
	uint64_t n = hw->scanout_calls;
	pthread_mutex_unlock(&hw->lock);
	return n;
}

static uint64_t hw_watched_calls(struct fake_hw *hw)
{
	pthread_mutex_lock(&hw->lock);
	uint64_t n = hw->watch_lx_calls;
	pthread_mutex_unlock(&hw->lock);
	return n;
}

static void hw_wait_scanout_entered(struct fake_hw *hw)
{
	pthread_mutex_lock(&hw->lock);
	while (!hw->scanout_entered)
		pthread_cond_wait(&hw->cv, &hw->lock);
	pthread_mutex_unlock(&hw->lock);
}

static void hw_release_scanout(struct fake_hw *hw)
{
	pthread_mutex_lock(&hw->lock);
	hw->allow_scanout_exit = true;
	pthread_cond_broadcast(&hw->cv);
	pthread_mutex_unlock(&hw->lock);
}

/* One wire connection to the display dispatcher, served on its own thread. */
struct test_conn {
	struct server_ctx sc;
	pthread_t srv;
	struct macrdna_client *cli;
	int lx; /* its address identifies this client to the display */
};

static void conn_open(struct test_conn *c, struct macrdnad_display *disp, uint32_t timeout_ms)
{
	memset(c, 0, sizeof(*c));
	c->sc.disp = disp;
	c->sc.fake_lx = &c->lx;
	atomic_init(&c->sc.scanout_dispatched, 0u);
	atomic_init(&c->sc.drained, 0u);
	atomic_init(&c->sc.display_gone, false);

	int sv[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	c->sc.fd = sv[0];
	assert(pthread_create(&c->srv, NULL, server_main, &c->sc) == 0);

	struct macrdna_client_opts opts = {
		.adopted_fd = sv[1],
		.flags = MACRDNA_CLIENT_ADOPT_FD,
		.timeout_ms = timeout_ms,
	};
	assert(macrdna_client_open(&opts, &c->cli) == 0);
}

static void conn_close(struct test_conn *c)
{
	macrdna_client_close(c->cli);
	pthread_join(c->srv, NULL);
}

/* Poll until *counter reaches want; false once timeout_ms has passed. */
static bool wait_for_count(atomic_uint *counter, unsigned want, unsigned timeout_ms)
{
	for (unsigned waited = 0; waited < timeout_ms; waited++) {
		if (atomic_load(counter) >= want)
			return true;
		usleep(1000);
	}
	return atomic_load(counter) >= want;
}

/* One LX_SCANOUT request with a valid payload; returns the call's status. */
static int32_t scanout_call(struct macrdna_client *cli)
{
	struct macrdna_lx_scanout_req sreq = {.version = 1, .op = 3, .layer = 1};
	struct macrdna_lx_scanout_resp sresp = {0};
	return macrdna_client_call(cli, MACRDNA_OP_LX_SCANOUT, &sreq, sizeof(sreq), &sresp,
	                           sizeof(sresp));
}

/* ------------------------------------------------------------------------- */
/* Connector probing and mode resolution                                      */
/* ------------------------------------------------------------------------- */

/* The connector's preferred mode is interlaced; progressive modes follow it. */
static const struct macrdna_display_mode_wire k_modes_interlaced_preferred[] = {
	{.width = 1920,
         .height = 1080,
         .refresh_mhz = 120000,
         .flags = MACRDNA_DISPLAY_MODE_PREFERRED | MACRDNA_DISPLAY_MODE_INTERLACE},
	{.width = 1280, .height = 720, .refresh_mhz = 60000},
	{.width = 1920, .height = 1200, .refresh_mhz = 75000},
	{.width = 1920, .height = 1080, .refresh_mhz = 60000},
};

/* Progressive modes of one size; the preferred one is not listed first. */
static const struct macrdna_display_mode_wire k_modes_preferred_not_first[] = {
	{.width = 1920, .height = 1080, .refresh_mhz = 144000},
	{.width = 1920,
         .height = 1080,
         .refresh_mhz = 60000,
         .flags = MACRDNA_DISPLAY_MODE_PREFERRED},
	{.width = 1920, .height = 1080, .refresh_mhz = 30000},
};

/* A connector that offers interlaced modes only. */
static const struct macrdna_display_mode_wire k_modes_interlaced_only[] = {
	{.width = 1920,
         .height = 1080,
         .refresh_mhz = 60000,
         .flags = MACRDNA_DISPLAY_MODE_PREFERRED | MACRDNA_DISPLAY_MODE_INTERLACE},
	{.width = 720,
         .height = 480,
         .refresh_mhz = 60000,
         .flags = MACRDNA_DISPLAY_MODE_INTERLACE},
};

/* Control-plane fixture: one connection to a display backed by the fake hardware. */
struct ctrl_fx {
	struct fake_hw hw;
	struct macrdnad_display *disp;
	struct test_conn conn;
};

static void ctrl_fx_open(struct ctrl_fx *fx, bool cold,
                         const struct macrdna_display_mode_wire *modes, uint32_t mode_count)
{
	assert(mode_count <= MACRDNA_DISPLAY_MODES_MAX);
	fake_hw_init(&fx->hw);
	fx->hw.cold_until_probed = cold;
	fx->hw.modes = modes;
	fx->hw.mode_count = mode_count;
	fx->disp = macrdnad_display_create(&g_fake_ops, &fx->hw, true);
	assert(fx->disp != NULL);
	conn_open(&fx->conn, fx->disp, 5000);
}

static void ctrl_fx_close(struct ctrl_fx *fx)
{
	conn_close(&fx->conn);
	macrdnad_display_destroy(fx->disp);
	fake_hw_fini(&fx->hw);
}

static int32_t ctrl_call(struct macrdna_client *cli, uint32_t subop, const char *connector,
                         uint32_t width, uint32_t height, uint32_t refresh_mhz,
                         struct macrdna_display_ctrl_resp *resp)
{
	struct macrdna_display_ctrl_req req;
	memset(&req, 0, sizeof(req));
	req.subop = subop;
	req.width = width;
	req.height = height;
	req.refresh_mhz = refresh_mhz;
	snprintf(req.connector, sizeof(req.connector), "%s", connector);
	memset(resp, 0, sizeof(*resp));
	return macrdna_client_call(cli, MACRDNA_OP_DISPLAY_CTRL, &req, sizeof(req), resp,
	                           sizeof(*resp));
}

/* OUTPUT_ON on DP-1 succeeds and reaches the driver with exactly this mode. */
static void expect_output_mode(struct ctrl_fx *fx, uint32_t width, uint32_t height,
                               uint32_t refresh_mhz, uint32_t want_w, uint32_t want_h,
                               uint32_t want_hz)
{
	struct macrdna_display_ctrl_resp resp;
	uint32_t calls = fx->hw.output_on_calls;

	assert(ctrl_call(fx->conn.cli, MACRDNA_DISP_OUTPUT_ON, "DP-1", width, height, refresh_mhz,
	                 &resp) == 0);
	assert(fx->hw.output_on_calls == calls + 1u);
	assert(fx->hw.output_on_w == want_w);
	assert(fx->hw.output_on_h == want_h);
	assert(fx->hw.output_on_hz == want_hz);
}

/* OUTPUT_ON fails with want_err and never reaches the driver. */
static void expect_output_rejected(struct ctrl_fx *fx, const char *connector, uint32_t width,
                                   uint32_t height, uint32_t refresh_mhz, int32_t want_err)
{
	struct macrdna_display_ctrl_resp resp;
	uint32_t calls = fx->hw.output_on_calls;

	assert(ctrl_call(fx->conn.cli, MACRDNA_DISP_OUTPUT_ON, connector, width, height,
	                 refresh_mhz, &resp) == want_err);
	assert(fx->hw.output_on_calls == calls);
}

static void test_explicit_connector_probes_unprobed_hardware(void)
{
	struct ctrl_fx fx;
	struct macrdna_display_ctrl_resp resp;

	/* MODES: the first query reads "unknown"; one probe makes the next show the connector. */
	ctrl_fx_open(&fx, true, NULL, 0);
	assert(ctrl_call(fx.conn.cli, MACRDNA_DISP_MODES, "DP-1", 0, 0, 0, &resp) == 0);
	assert(resp.u.modes.status == 1);
	assert(resp.u.modes.count == 2);
	assert(resp.u.modes.mode[1].width == 3840);
	assert(fx.hw.probe_calls == 1);
	/* A connector whose state is known is not probed again. */
	assert(ctrl_call(fx.conn.cli, MACRDNA_DISP_MODES, "DP-1", 0, 0, 0, &resp) == 0);
	assert(resp.u.modes.count == 2);
	assert(fx.hw.probe_calls == 1);
	ctrl_fx_close(&fx);

	/* MONITOR behaves the same way. */
	ctrl_fx_open(&fx, true, NULL, 0);
	assert(ctrl_call(fx.conn.cli, MACRDNA_DISP_MONITOR, "DP-1", 0, 0, 0, &resp) == 0);
	assert(resp.u.monitor.status == 1);
	assert(strcmp(resp.u.monitor.name, "TEST4K") == 0);
	assert(fx.hw.probe_calls == 1);
	ctrl_fx_close(&fx);

	/* OUTPUT_ON with the mode left to the daemon probes before it reads the mode list. */
	ctrl_fx_open(&fx, true, NULL, 0);
	expect_output_mode(&fx, 0, 0, 0, 3840, 2160, 60000);
	assert(strcmp(fx.hw.output_on_conn, "DP-1") == 0);
	assert(fx.hw.probe_calls == 1);
	/* A fully specified mode goes straight to the driver. */
	expect_output_mode(&fx, 1920, 1080, 60000, 1920, 1080, 60000);
	assert(fx.hw.probe_calls == 1);
	ctrl_fx_close(&fx);

	/* A failing probe is reported instead of being hidden behind stale state. */
	ctrl_fx_open(&fx, true, NULL, 0);
	fx.hw.probe_rc = -MACRDNA_LX_EIO;
	assert(ctrl_call(fx.conn.cli, MACRDNA_DISP_MODES, "DP-1", 0, 0, 0, &resp) ==
	       -MACRDNA_LX_EIO);
	assert(ctrl_call(fx.conn.cli, MACRDNA_DISP_MONITOR, "DP-1", 0, 0, 0, &resp) ==
	       -MACRDNA_LX_EIO);
	expect_output_rejected(&fx, "DP-1", 0, 0, 0, -MACRDNA_LX_EIO);
	ctrl_fx_close(&fx);

	printf("[PASS] explicit_connector_probes_unprobed_hardware\n");
}

static void test_output_on_never_picks_interlaced_modes(void)
{
	struct ctrl_fx fx;

	/* The advertised preferred mode is interlaced: resolution falls to the first progressive one. */
	ctrl_fx_open(&fx, false, k_modes_interlaced_preferred,
	             (uint32_t)ARRAY_LEN(k_modes_interlaced_preferred));
	expect_output_mode(&fx, 0, 0, 0, 1280, 720, 60000);
	/* A size-only request skips the interlaced entry of that size. */
	expect_output_mode(&fx, 1920, 1080, 0, 1920, 1080, 60000);
	/* The size must match in both dimensions. */
	expect_output_mode(&fx, 1920, 1200, 0, 1920, 1200, 75000);
	/* The only 120 Hz mode is interlaced, so a 120 Hz request matches nothing. */
	expect_output_rejected(&fx, "DP-1", 0, 0, 120000, -MACRDNA_LX_EINVAL);
	ctrl_fx_close(&fx);

	/* Among matching progressive modes the preferred one wins over earlier entries. */
	ctrl_fx_open(&fx, false, k_modes_preferred_not_first,
	             (uint32_t)ARRAY_LEN(k_modes_preferred_not_first));
	expect_output_mode(&fx, 0, 0, 0, 1920, 1080, 60000);
	expect_output_mode(&fx, 1920, 1080, 0, 1920, 1080, 60000);
	expect_output_mode(&fx, 0, 0, 30000, 1920, 1080, 30000);
	ctrl_fx_close(&fx);

	/*
	 * A connector with only interlaced modes has nothing to light: left to the
	 * daemon there is no mode to pick, and a named size matches none.
	 */
	ctrl_fx_open(&fx, false, k_modes_interlaced_only,
	             (uint32_t)ARRAY_LEN(k_modes_interlaced_only));
	expect_output_rejected(&fx, "DP-1", 0, 0, 0, -MACRDNA_LX_ENOENT);
	expect_output_rejected(&fx, "DP-1", 1920, 1080, 0, -MACRDNA_LX_EINVAL);
	ctrl_fx_close(&fx);

	printf("[PASS] output_on_never_picks_interlaced_modes\n");
}

static void test_output_on_rejects_half_specified_size(void)
{
	struct ctrl_fx fx;

	ctrl_fx_open(&fx, false, NULL, 0);
	expect_output_rejected(&fx, "DP-1", 1920, 0, 0, -MACRDNA_LX_EINVAL);
	expect_output_rejected(&fx, "DP-1", 0, 1080, 0, -MACRDNA_LX_EINVAL);
	expect_output_rejected(&fx, "DP-1", 1920, 0, 60000, -MACRDNA_LX_EINVAL);
	expect_output_rejected(&fx, "auto", 0, 1080, 60000, -MACRDNA_LX_EINVAL);
	expect_output_rejected(&fx, "", 1920, 0, 0, -MACRDNA_LX_EINVAL);
	/* Rejected before the hardware was consulted. */
	assert(fx.hw.probe_calls == 0);
	ctrl_fx_close(&fx);

	printf("[PASS] output_on_rejects_half_specified_size\n");
}

static void test_output_on_rejects_unmatched_mode(void)
{
	struct ctrl_fx fx;

	/* Default modes: 2560x1440 at 144 Hz and a preferred 3840x2160 at 60 Hz. */
	ctrl_fx_open(&fx, false, NULL, 0);
	/* A size the connector does not offer. */
	expect_output_rejected(&fx, "DP-1", 1280, 720, 0, -MACRDNA_LX_EINVAL);
	expect_output_rejected(&fx, "auto", 1280, 720, 0, -MACRDNA_LX_EINVAL);
	/* A refresh rate it does not offer. */
	expect_output_rejected(&fx, "DP-1", 0, 0, 75000, -MACRDNA_LX_EINVAL);
	/* Refresh rates match within 50 mHz and not beyond. */
	expect_output_mode(&fx, 0, 0, 144050, 2560, 1440, 144050);
	expect_output_mode(&fx, 0, 0, 143950, 2560, 1440, 143950);
	expect_output_rejected(&fx, "DP-1", 0, 0, 144051, -MACRDNA_LX_EINVAL);
	expect_output_rejected(&fx, "DP-1", 0, 0, 143949, -MACRDNA_LX_EINVAL);
	ctrl_fx_close(&fx);

	/* A connector that lists no modes has nothing to match against. */
	ctrl_fx_open(&fx, false, k_modes_interlaced_only, 0);
	expect_output_rejected(&fx, "DP-1", 0, 0, 0, -MACRDNA_LX_ENOENT);
	expect_output_rejected(&fx, "DP-1", 1920, 1080, 0, -MACRDNA_LX_ENOENT);
	expect_output_rejected(&fx, "DP-1", 0, 0, 60000, -MACRDNA_LX_ENOENT);
	ctrl_fx_close(&fx);

	printf("[PASS] output_on_rejects_unmatched_mode\n");
}

/* ------------------------------------------------------------------------- */
/* Scanout queue lifecycle                                                    */
/* ------------------------------------------------------------------------- */

static void test_disconnect_cancels_unstarted_scanout(void)
{
	struct fake_hw hw;
	fake_hw_init(&hw);
	hw.block_scanout = true;

	struct macrdnad_display *disp = macrdnad_display_create(&g_fake_ops, &hw, true);
	assert(disp != NULL);

	struct test_conn busy, leaving;
	conn_open(&busy, disp, 15000);
	conn_open(&leaving, disp, 15000);
	hw.watch_lx = &leaving.lx;

	/* One client's job holds the only scanout worker inside the hardware; another of its jobs waits. */
	struct blocked_scanout_args busy_call[3] = {
		{.cli = busy.cli, .rc = 0},
		{.cli = busy.cli, .rc = 0},
		{.cli = busy.cli, .rc = 0},
	};
	pthread_t busy_th[3];
	assert(pthread_create(&busy_th[0], NULL, blocked_scanout_caller, &busy_call[0]) == 0);
	hw_wait_scanout_entered(&hw);
	assert(pthread_create(&busy_th[1], NULL, blocked_scanout_caller, &busy_call[1]) == 0);
	assert(wait_for_count(&busy.sc.scanout_dispatched, 2, 10000));

	/* Another client queues jobs behind them, then disconnects. */
	enum { QUEUED = 3 };
	struct blocked_scanout_args queued_call[QUEUED];
	pthread_t queued_th[QUEUED];
	for (int i = 0; i < QUEUED; i++) {
		queued_call[i] = (struct blocked_scanout_args){.cli = leaving.cli, .rc = 0};
		assert(pthread_create(&queued_th[i], NULL, blocked_scanout_caller,
		                      &queued_call[i]) == 0);
	}
	assert(wait_for_count(&leaving.sc.scanout_dispatched, QUEUED, 10000));

	macrdna_client_close(leaving.cli);
	for (int i = 0; i < QUEUED; i++) {
		pthread_join(queued_th[i], NULL);
		assert(queued_call[i].rc == -MACRDNA_LX_ENODEV);
	}

	/*
	 * The disconnect handler drops the unstarted jobs and returns while the
	 * worker is still occupied; it does not wait for them to run.
	 */
	assert(wait_for_count(&leaving.sc.drained, 1, 5000));
	pthread_join(leaving.srv, NULL);
	assert(hw_scanout_calls(&hw) == 1);
	assert(hw_watched_calls(&hw) == 0);

	/*
	 * The remaining client's jobs are untouched and it can still queue more.
	 * Jobs run in submission order, so once the job submitted after the
	 * disconnect has run, nothing of the departed client's can still be
	 * queued ahead of it.
	 */
	assert(pthread_create(&busy_th[2], NULL, blocked_scanout_caller, &busy_call[2]) == 0);
	assert(wait_for_count(&busy.sc.scanout_dispatched, 3, 10000));
	hw_release_scanout(&hw);
	for (int i = 0; i < 3; i++) {
		pthread_join(busy_th[i], NULL);
		assert(busy_call[i].rc == 0);
	}
	assert(hw_scanout_calls(&hw) == 3);
	assert(hw_watched_calls(&hw) == 0);

	conn_close(&busy);
	macrdnad_display_destroy(disp);
	fake_hw_fini(&hw);
	printf("[PASS] disconnect_cancels_unstarted_scanout\n");
}

static void test_scanout_queue_is_bounded_per_client(void)
{
	struct fake_hw hw;
	fake_hw_init(&hw);
	hw.block_scanout = true;

	struct macrdnad_display *disp = macrdnad_display_create(&g_fake_ops, &hw, true);
	assert(disp != NULL);

	struct test_conn heavy, other;
	conn_open(&heavy, disp, 10000);
	conn_open(&other, disp, 10000);

	/* The first job blocks inside the hardware; the rest wait in the queue. */
	struct blocked_scanout_args calls[SCANOUT_QUEUE_LIMIT];
	pthread_t threads[SCANOUT_QUEUE_LIMIT];
	for (unsigned i = 0; i < SCANOUT_QUEUE_LIMIT; i++) {
		calls[i] = (struct blocked_scanout_args){.cli = heavy.cli, .rc = 0};
		assert(pthread_create(&threads[i], NULL, blocked_scanout_caller, &calls[i]) == 0);
	}
	assert(wait_for_count(&heavy.sc.scanout_dispatched, SCANOUT_QUEUE_LIMIT, 10000));

	/* One more would exceed the bound: it is refused at once instead of queued. */
	assert(scanout_call(heavy.cli) == -MACRDNA_LX_EAGAIN);

	/* The bound belongs to each client: another client can fill its own share meanwhile. */
	struct blocked_scanout_args other_calls[SCANOUT_QUEUE_LIMIT];
	pthread_t other_threads[SCANOUT_QUEUE_LIMIT];
	for (unsigned i = 0; i < SCANOUT_QUEUE_LIMIT; i++) {
		other_calls[i] = (struct blocked_scanout_args){.cli = other.cli, .rc = 0};
		assert(pthread_create(&other_threads[i], NULL, blocked_scanout_caller,
		                      &other_calls[i]) == 0);
	}
	assert(wait_for_count(&other.sc.scanout_dispatched, SCANOUT_QUEUE_LIMIT, 10000));
	assert(scanout_call(other.cli) == -MACRDNA_LX_EAGAIN);

	hw_release_scanout(&hw);
	for (unsigned i = 0; i < SCANOUT_QUEUE_LIMIT; i++) {
		pthread_join(threads[i], NULL);
		assert(calls[i].rc == 0);
		pthread_join(other_threads[i], NULL);
		assert(other_calls[i].rc == 0);
	}
	assert(hw_scanout_calls(&hw) == 2u * SCANOUT_QUEUE_LIMIT);

	/* Finished jobs free their slots. */
	assert(scanout_call(heavy.cli) == 0);

	conn_close(&other);
	conn_close(&heavy);
	macrdnad_display_destroy(disp);
	fake_hw_fini(&hw);
	printf("[PASS] scanout_queue_is_bounded_per_client\n");
}

static void *destroy_display_thread(void *arg)
{
	macrdnad_display_destroy((struct macrdnad_display *)arg);
	return NULL;
}

static void test_shutdown_abandons_queued_scanout(void)
{
	struct fake_hw hw;
	fake_hw_init(&hw);
	hw.block_scanout = true;

	struct macrdnad_display *disp = macrdnad_display_create(&g_fake_ops, &hw, true);
	assert(disp != NULL);

	struct test_conn conn;
	conn_open(&conn, disp, 10000);

	/* The client sits at its bound: one job inside the hardware, the rest queued. */
	struct blocked_scanout_args calls[SCANOUT_QUEUE_LIMIT];
	pthread_t threads[SCANOUT_QUEUE_LIMIT];
	for (unsigned i = 0; i < SCANOUT_QUEUE_LIMIT; i++) {
		calls[i] = (struct blocked_scanout_args){.cli = conn.cli, .rc = 0};
		assert(pthread_create(&threads[i], NULL, blocked_scanout_caller, &calls[i]) == 0);
	}
	assert(wait_for_count(&conn.sc.scanout_dispatched, SCANOUT_QUEUE_LIMIT, 10000));

	/*
	 * Shutdown cannot finish while the worker is inside the hardware, so wait
	 * until it is: a worker that had not started a job would simply exit.
	 */
	hw_wait_scanout_entered(&hw);
	pthread_t destroyer;
	assert(pthread_create(&destroyer, NULL, destroy_display_thread, disp) == 0);

	/*
	 * At its bound the client is refused with EAGAIN until shutdown begins and
	 * with ESHUTDOWN after; nothing is queued by these requests.
	 */
	int32_t rc = -MACRDNA_LX_EAGAIN;
	for (unsigned tries = 0; tries < 10000 && rc == -MACRDNA_LX_EAGAIN; tries++) {
		rc = scanout_call(conn.cli);
		if (rc == -MACRDNA_LX_EAGAIN)
			usleep(1000);
	}
	assert(rc == -MACRDNA_LX_ESHUTDOWN);

	/* The job in the hardware completes; the queued ones are never executed. */
	hw_release_scanout(&hw);
	pthread_join(destroyer, NULL);
	assert(hw_scanout_calls(&hw) == 1);
	assert(hw.stop_calls == 1);

	atomic_store(&conn.sc.display_gone, true);
	conn_close(&conn);
	unsigned answered = 0;
	for (unsigned i = 0; i < SCANOUT_QUEUE_LIMIT; i++) {
		pthread_join(threads[i], NULL);
		/*
		 * Only the job that ran can have a reply, and the client may close
		 * before it reads it; the queued jobs never answer, so closing fails them.
		 */
		assert(calls[i].rc == 0 || calls[i].rc == -MACRDNA_LX_ENODEV);
		if (calls[i].rc == 0)
			answered++;
	}
	assert(answered <= 1);

	fake_hw_fini(&hw);
	printf("[PASS] shutdown_abandons_queued_scanout\n");
}

static void test_scanout_rejects_unterminated_connector(void)
{
	struct fake_hw hw;
	fake_hw_init(&hw);

	struct macrdnad_display *disp = macrdnad_display_create(&g_fake_ops, &hw, true);
	assert(disp != NULL);

	struct test_conn conn;
	conn_open(&conn, disp, 5000);

	struct macrdna_lx_scanout_req req = {.version = 1, .op = 3, .layer = 1};
	memset(req.connector, 'A', sizeof(req.connector)); /* no NUL terminator */

	int32_t rc =
		macrdna_client_call(conn.cli, MACRDNA_OP_LX_SCANOUT, &req, sizeof(req), NULL, 0);
	assert(rc == -MACRDNA_LX_EINVAL);
	assert(hw_scanout_calls(&hw) == 0);

	conn_close(&conn);
	macrdnad_display_destroy(disp);
	fake_hw_fini(&hw);
	printf("[PASS] scanout_rejects_unterminated_connector\n");
}

int main(void)
{
	/* A deadlocked regression ends the run instead of hanging it. */
	alarm(120);

	test_disabled_returns_enodev();
	test_enabled_ctrl_and_scanout();
	test_disconnect_drains_inflight_scanout();
	test_explicit_connector_probes_unprobed_hardware();
	test_output_on_never_picks_interlaced_modes();
	test_output_on_rejects_half_specified_size();
	test_output_on_rejects_unmatched_mode();
	test_disconnect_cancels_unstarted_scanout();
	test_scanout_queue_is_bounded_per_client();
	test_shutdown_abandons_queued_scanout();
	test_scanout_rejects_unterminated_connector();
	printf("ALL MACRDNA DISPLAY WIRE SUITES PASSED (11/11)\n");
	return 0;
}
