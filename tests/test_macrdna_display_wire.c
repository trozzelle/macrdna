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
	pthread_cond_t  cv;
	bool            block_scanout;
	bool            scanout_entered;
	bool            allow_scanout_exit;
	uint32_t        stop_calls;
	uint32_t        attach_calls;
	uint32_t        output_on_w;
	uint32_t        output_on_h;
	uint32_t        output_on_hz;
	char            output_on_conn[32];
	uint32_t        last_pattern;
	char            last_pattern_conn[32];
	uint64_t        scanout_calls;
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
	return fake_status(ctx, out);
}

static int fake_modes(void *ctx, const char *connector, struct macrdna_display_modes_wire *out)
{
	(void)ctx;
	if (!connector || strcmp(connector, "DP-1") != 0)
		return -MACRDNA_LX_ENOENT;
	out->version = 1;
	out->status = 1;
	out->count = 2;
	out->total = 2;
	out->width_mm = 700;
	out->height_mm = 390;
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
	(void)ctx;
	if (!connector || strcmp(connector, "DP-1") != 0)
		return -MACRDNA_LX_ENOENT;
	out->status = 1;
	out->width_mm = 700;
	out->height_mm = 390;
	snprintf(out->name, sizeof(out->name), "TEST4K");
	return 0;
}

static int fake_output_on(void *ctx, const char *connector, uint32_t w, uint32_t h,
			  uint32_t hz, struct macrdna_display_report_wire *out)
{
	struct fake_hw *hw = (struct fake_hw *)ctx;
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

static int fake_scanout(void *ctx, void *lx,
			const struct macrdna_lx_scanout_req *req,
			struct macrdna_lx_scanout_state *state)
{
	struct fake_hw *hw = (struct fake_hw *)ctx;
	(void)lx;
	pthread_mutex_lock(&hw->lock);
	hw->scanout_calls++;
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
	.status        = fake_status,
	.probe         = fake_probe,
	.modes         = fake_modes,
	.monitor       = fake_monitor,
	.output_on     = fake_output_on,
	.output_off    = fake_output_off,
	.show_pattern  = fake_show_pattern,
	.stats         = fake_stats,
	.stop          = fake_stop,
	.attach_client = fake_attach,
	.scanout       = fake_scanout,
};

struct server_ctx {
	int                      fd;
	struct macrdnad_display *disp;
	void                    *fake_lx;
};

static void on_req(struct macrdna_peer *peer, const struct macrdna_msg_hdr *hdr,
		   const uint8_t *payload, void *user_ctx)
{
	struct server_ctx *sc = (struct server_ctx *)user_ctx;
	if (hdr->op == MACRDNA_OP_DISPLAY_CTRL) {
		macrdnad_display_handle_ctrl(sc->disp, peer, hdr->req_id, payload, hdr->payload_len);
	} else if (hdr->op == MACRDNA_OP_LX_SCANOUT) {
		macrdnad_display_handle_scanout(sc->disp, peer, sc->fake_lx, hdr->req_id,
						payload, hdr->payload_len);
	} else {
		(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, -MACRDNA_LX_ENOTTY, NULL, 0);
	}
}

static void on_disc(struct macrdna_peer *peer, int32_t reason, void *user_ctx)
{
	(void)peer;
	(void)reason;
	struct server_ctx *sc = (struct server_ctx *)user_ctx;
	macrdnad_display_drain_client(sc->disp, sc->fake_lx);
}

static void *server_main(void *arg)
{
	struct server_ctx *sc = (struct server_ctx *)arg;
	struct macrdna_peer_callbacks cb = {
		.on_request    = on_req,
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
	struct server_ctx sc = { .fd = sv[0], .disp = disp, .fake_lx = &dummy_lx };
	pthread_t th;
	assert(pthread_create(&th, NULL, server_main, &sc) == 0);

	struct macrdna_client_opts opts = {
		.adopted_fd = sv[1],
		.flags = MACRDNA_CLIENT_ADOPT_FD,
		.timeout_ms = 2000,
	};
	struct macrdna_client *cli = NULL;
	assert(macrdna_client_open(&opts, &cli) == 0);

	struct macrdna_display_ctrl_req creq = { .subop = MACRDNA_DISP_STATUS };
	struct macrdna_display_ctrl_resp cresp = {0};
	assert(macrdna_client_call(cli, MACRDNA_OP_DISPLAY_CTRL,
				   &creq, sizeof(creq), &cresp, sizeof(cresp)) == -MACRDNA_LX_ENODEV);

	struct macrdna_lx_scanout_req sreq = { .version = 1, .op = 5 };
	struct macrdna_lx_scanout_resp sresp = {0};
	assert(macrdna_client_call(cli, MACRDNA_OP_LX_SCANOUT,
				   &sreq, sizeof(sreq), &sresp, sizeof(sresp)) == -MACRDNA_LX_ENODEV);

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
	struct server_ctx sc = { .fd = sv[0], .disp = disp, .fake_lx = &dummy_lx };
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
	struct macrdna_display_ctrl_req creq = { .subop = MACRDNA_DISP_PROBE };
	struct macrdna_display_ctrl_resp cresp = {0};
	assert(macrdna_client_call(cli, MACRDNA_OP_DISPLAY_CTRL,
				   &creq, sizeof(creq), &cresp, sizeof(cresp)) == 0);
	assert(cresp.u.report.connectors == 2);
	assert(strcmp(cresp.u.report.connector[1].name, "DP-1") == 0);

	/* 2. MODES with "auto" connector resolution */
	memset(&creq, 0, sizeof(creq));
	creq.subop = MACRDNA_DISP_MODES;
	snprintf(creq.connector, sizeof(creq.connector), "auto");
	assert(macrdna_client_call(cli, MACRDNA_OP_DISPLAY_CTRL,
				   &creq, sizeof(creq), &cresp, sizeof(cresp)) == 0);
	assert(cresp.u.modes.count == 2);
	assert(cresp.u.modes.mode[1].width == 3840);

	/* 3. MONITOR */
	memset(&creq, 0, sizeof(creq));
	creq.subop = MACRDNA_DISP_MONITOR;
	assert(macrdna_client_call(cli, MACRDNA_OP_DISPLAY_CTRL,
				   &creq, sizeof(creq), &cresp, sizeof(cresp)) == 0);
	assert(strcmp(cresp.u.monitor.name, "TEST4K") == 0);

	/* 4. OUTPUT_ON auto with preferred mode resolution */
	memset(&creq, 0, sizeof(creq));
	creq.subop = MACRDNA_DISP_OUTPUT_ON;
	snprintf(creq.connector, sizeof(creq.connector), "auto");
	assert(macrdna_client_call(cli, MACRDNA_OP_DISPLAY_CTRL,
				   &creq, sizeof(creq), &cresp, sizeof(cresp)) == 0);
	assert(strcmp(hw.output_on_conn, "DP-1") == 0);
	assert(hw.output_on_w == 3840 && hw.output_on_h == 2160 && hw.output_on_hz == 60000);

	/* 5. SHOW_PATTERN + invalid pattern rejection */
	memset(&creq, 0, sizeof(creq));
	creq.subop = MACRDNA_DISP_SHOW_PATTERN;
	creq.pattern = 2;
	assert(macrdna_client_call(cli, MACRDNA_OP_DISPLAY_CTRL,
				   &creq, sizeof(creq), &cresp, sizeof(cresp)) == 0);
	assert(hw.last_pattern == 2 && strcmp(hw.last_pattern_conn, "<auto>") == 0);

	creq.pattern = 9;
	assert(macrdna_client_call(cli, MACRDNA_OP_DISPLAY_CTRL,
				   &creq, sizeof(creq), &cresp, sizeof(cresp)) == -MACRDNA_LX_EINVAL);

	/* 6. STATS & OUTPUT_OFF */
	memset(&creq, 0, sizeof(creq));
	creq.subop = MACRDNA_DISP_STATS;
	assert(macrdna_client_call(cli, MACRDNA_OP_DISPLAY_CTRL,
				   &creq, sizeof(creq), &cresp, sizeof(cresp)) == 0);
	assert(cresp.u.stats.frames_flipped == 41);

	memset(&creq, 0, sizeof(creq));
	creq.subop = MACRDNA_DISP_OUTPUT_OFF;
	assert(macrdna_client_call(cli, MACRDNA_OP_DISPLAY_CTRL,
				   &creq, sizeof(creq), &cresp, sizeof(cresp)) == 0);

	/* 7. Truncated payload rejected */
	uint8_t tiny[4] = {0};
	assert(macrdna_client_call(cli, MACRDNA_OP_DISPLAY_CTRL,
				   tiny, sizeof(tiny), &cresp, sizeof(cresp)) == -MACRDNA_LX_EINVAL);

	/* 8. Async LX_SCANOUT success + driver error propagation */
	struct macrdna_lx_scanout_req sreq = { .version = 1, .op = 3, .layer = 1 };
	struct macrdna_lx_scanout_resp sresp = {0};
	assert(macrdna_client_call(cli, MACRDNA_OP_LX_SCANOUT,
				   &sreq, sizeof(sreq), &sresp, sizeof(sresp)) == 0);
	assert(sresp.driver_result == 0);
	assert(sresp.state.width == 3840 && strcmp(sresp.state.connector, "DP-1") == 0);

	sreq.op = 99u;
	assert(macrdna_client_call(cli, MACRDNA_OP_LX_SCANOUT,
				   &sreq, sizeof(sreq), &sresp, sizeof(sresp)) == 0);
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
	int32_t                rc;
};

static void *blocked_scanout_caller(void *arg)
{
	struct blocked_scanout_args *a = (struct blocked_scanout_args *)arg;
	struct macrdna_lx_scanout_req sreq = { .version = 1, .op = 3, .layer = 1 };
	struct macrdna_lx_scanout_resp sresp = {0};
	a->rc = macrdna_client_call(a->cli, MACRDNA_OP_LX_SCANOUT,
				    &sreq, sizeof(sreq), &sresp, sizeof(sresp));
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
	struct server_ctx sc = { .fd = sv[0], .disp = disp, .fake_lx = &dummy_lx };
	pthread_t srv_th;
	assert(pthread_create(&srv_th, NULL, server_main, &sc) == 0);

	struct macrdna_client_opts opts = {
		.adopted_fd = sv[1],
		.flags = MACRDNA_CLIENT_ADOPT_FD,
		.timeout_ms = 5000,
	};
	struct macrdna_client *cli = NULL;
	assert(macrdna_client_open(&opts, &cli) == 0);

	struct blocked_scanout_args call = { .cli = cli, .rc = 0 };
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

int main(void)
{
	test_disabled_returns_enodev();
	test_enabled_ctrl_and_scanout();
	test_disconnect_drains_inflight_scanout();
	printf("ALL MACRDNA DISPLAY WIRE SUITES PASSED (3/3)\n");
	return 0;
}
