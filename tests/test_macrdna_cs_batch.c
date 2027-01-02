/*
 * Offline ASan/UBSan test suite for fire-and-forget (NOREPLY) CS pipelining,
 * bounded daemon -ENOMEM retry, sticky error latching, and WAIT_FOR_SUBMIT /
 * MACRDNA_NOREPLY_CS=0 fallback across socketpair(AF_UNIX, SOCK_STREAM) and
 * the libmlg_drm + mlg_transport_macrdna client stack.
 */
#include "macrdna_mlg_ext.h"
#include "macrdna_wire.h"
#include "mlg_drm.h"
#include "mlg_uapi.h"

#include <rt/lx_abi.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define CHECK(cond)                                                                                \
	do {                                                                                       \
		if (!(cond)) {                                                                     \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);   \
			abort();                                                                   \
		}                                                                                  \
	} while (0)

#define DAEMON_FD 9

static uint64_t monotonic_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int dummy_va_to_slab(void *ctx, const void *va, uint32_t *slab_id, uint64_t *off,
                            uint64_t *rem)
{
	(void)ctx;
	(void)va;
	(void)slab_id;
	(void)off;
	(void)rem;
	return -1;
}

static int dummy_slab_fd(void *ctx, uint32_t slab_id, size_t *size)
{
	(void)ctx;
	(void)slab_id;
	(void)size;
	return -1;
}

static bool test_is_lx_gpu_op(uint16_t op)
{
	switch (op) {
	case MACRDNA_OP_LX_CLOSE:
	case MACRDNA_OP_LX_MUNMAP:
	case MACRDNA_OP_HSA_BO_FREE:
	case MACRDNA_OP_HSA_QUEUE_DESTROY:
	case MACRDNA_OP_HSA_EVENT_DESTROY:
		return false;
	case MACRDNA_OP_LX_OPEN:
	case MACRDNA_OP_LX_IOCTL:
	case MACRDNA_OP_LX_MMAP:
	case MACRDNA_OP_LX_MMAP_COMMIT:
	case MACRDNA_OP_LX_BAR_RW:
	case MACRDNA_OP_LX_KFD_TOPOLOGY:
	case MACRDNA_OP_LX_SCANOUT:
		return true;
	default:
		return op >= MACRDNA_OP_HSA_INFO && op < MACRDNA_OP_IMPORT_IOSURF;
	}
}

/* ------------------------------------------------------------------------- */
/* Part A: Direct socketpair(AF_UNIX, SOCK_STREAM) mock macrdnad tests       */
/* ------------------------------------------------------------------------- */

struct sp_server {
	int fd;
	pthread_t thread;
	pthread_t serve_tid;
	atomic_int latched_err;

	/* FIFO sequence tracking */
	uint32_t seq_log[64];
	uint32_t seq_count;
	uint32_t ping_saw_count;
	bool all_inline_same_thread;

	/* Fault / retry injection */
	int fail_next_err;
	uint32_t enomem_inject_count;
	uint32_t enomem_attempts;
	uint32_t ioctl_calls;
	uint32_t dropped_noreply;
	uint32_t munmap_calls;
	uint32_t close_calls;
};

static void sp_latch_err(struct sp_server *srv, int err)
{
	int val = (err < 0) ? err : -MACRDNA_LX_ECANCELED;
	int expected = 0;
	(void)atomic_compare_exchange_strong_explicit(&srv->latched_err, &expected, val,
	                                              memory_order_acq_rel, memory_order_acquire);
}

static int sp_mock_rt_lx_ioctl(struct sp_server *srv, uint32_t cmd, const void *frame,
                               size_t frame_bytes, int64_t *result_out)
{
	srv->ioctl_calls++;
	if (srv->enomem_inject_count > 0) {
		srv->enomem_inject_count--;
		srv->enomem_attempts++;
		*result_out = -MACRDNA_LX_ENOMEM;
		return 0;
	}
	if (srv->fail_next_err != 0) {
		int err = srv->fail_next_err;
		srv->fail_next_err = 0;
		*result_out = err;
		return 0;
	}
	if (cmd == (uint32_t)DRM_IOCTL_AMDGPU_CS && frame_bytes >= sizeof(uint32_t)) {
		uint32_t seq = 0;
		memcpy(&seq, frame, sizeof(seq));
		if (srv->seq_count < 64u)
			srv->seq_log[srv->seq_count++] = seq;
	}
	*result_out = 0;
	return 0;
}

static void sp_on_open(struct macrdna_peer *peer, void *user_ctx)
{
	(void)peer;
	struct sp_server *srv = (struct sp_server *)user_ctx;
	srv->serve_tid = pthread_self();
	srv->all_inline_same_thread = true;
}

static void sp_on_request(struct macrdna_peer *peer, const struct macrdna_msg_hdr *hdr,
                          const uint8_t *payload, void *user_ctx)
{
	struct sp_server *srv = (struct sp_server *)user_ctx;

	int latched = atomic_load_explicit(&srv->latched_err, memory_order_acquire);
	if (latched != 0 && test_is_lx_gpu_op(hdr->op)) {
		if (!(hdr->flags & MACRDNA_FLAG_NOREPLY)) {
			struct macrdna_reply_spec rs = {
				.op = hdr->op,
				.req_id = hdr->req_id,
				.flags = MACRDNA_FLAG_ERR_LATCHED,
				.status = latched,
			};
			(void)macrdna_peer_reply(peer, &rs);
		} else {
			srv->dropped_noreply++;
		}
		return;
	}

	if (hdr->op == MACRDNA_OP_PING) {
		srv->ping_saw_count = srv->seq_count;
		(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, 0, NULL, 0);
		return;
	}

	if (hdr->op == MACRDNA_OP_LX_MUNMAP) {
		srv->munmap_calls++;
		(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, 0, NULL, 0);
		return;
	}

	if (hdr->op == MACRDNA_OP_LX_CLOSE) {
		srv->close_calls++;
		(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, 0, NULL, 0);
		return;
	}

	if (hdr->op == MACRDNA_OP_LX_IOCTL) {
		bool want_noreply = (hdr->flags & MACRDNA_FLAG_NOREPLY) != 0;
		if (hdr->payload_len < sizeof(struct macrdna_lx_ioctl_req)) {
			if (!want_noreply)
				(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id,
				                                -MACRDNA_LX_EINVAL, NULL, 0);
			else
				sp_latch_err(srv, -MACRDNA_LX_EINVAL);
			return;
		}
		struct macrdna_lx_ioctl_req req;
		memcpy(&req, payload, sizeof(req));
		const void *frame = payload + sizeof(req);
		size_t frame_bytes = hdr->payload_len - sizeof(req);

		if (want_noreply) {
			if (!pthread_equal(pthread_self(), srv->serve_tid))
				srv->all_inline_same_thread = false;

			uint64_t deadline_ns = monotonic_ns() + 50ULL * 1000000ULL;
			uint64_t backoff_us = 250ULL;
			int r = 0;
			int64_t result = 0;
			for (;;) {
				result = 0;
				r = sp_mock_rt_lx_ioctl(srv, req.cmd, frame, frame_bytes, &result);
				if (r != -MACRDNA_LX_ENOMEM &&
				    !(r == 0 && result == -MACRDNA_LX_ENOMEM))
					break;
				uint64_t now_ns = monotonic_ns();
				if (now_ns >= deadline_ns)
					break;
				uint64_t rem_us = (deadline_ns - now_ns) / 1000ULL;
				if (rem_us == 0)
					break;
				uint64_t sleep_us = backoff_us < rem_us ? backoff_us : rem_us;
				usleep((useconds_t)sleep_us);
				if (backoff_us < 4000ULL)
					backoff_us *= 2ULL;
			}
			if (r != 0 || result < 0)
				sp_latch_err(srv, (r != 0) ? r : (int)result);
			return;
		}

		int64_t result = 0;
		int r = sp_mock_rt_lx_ioctl(srv, req.cmd, frame, frame_bytes, &result);
		if (r != 0) {
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, r, NULL, 0);
			return;
		}
		struct macrdna_lx_ioctl_resp resp = {.result = result};
		(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, 0, &resp, sizeof(resp));
		return;
	}

	(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, -MACRDNA_LX_ENOTTY, NULL, 0);
}

static void *sp_server_main(void *arg)
{
	struct sp_server *srv = (struct sp_server *)arg;
	static const struct macrdna_peer_callbacks cb = {
		.on_open = sp_on_open,
		.on_request = sp_on_request,
	};
	const struct macrdna_slab_ops slabs = {
		.va_to_slab = dummy_va_to_slab,
		.slab_fd = dummy_slab_fd,
	};
	(void)macrdna_peer_serve(srv->fd, &slabs, &cb, srv);
	return NULL;
}

static void sp_start(struct sp_server *srv, struct macrdna_client **cli_out)
{
	memset(srv, 0, sizeof(*srv));
	int sv[2] = {-1, -1};
	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	srv->fd = sv[1];
	CHECK(pthread_create(&srv->thread, NULL, sp_server_main, srv) == 0);

	struct macrdna_client_opts opts = {
		.adopted_fd = sv[0],
		.flags = MACRDNA_CLIENT_ADOPT_FD,
		.timeout_ms = 5000u,
	};
	CHECK(macrdna_client_open(&opts, cli_out) == 0);
}

static void sp_stop(struct sp_server *srv, struct macrdna_client *cli)
{
	macrdna_client_close(cli);
	CHECK(pthread_join(srv->thread, NULL) == 0);
}

static void send_sp_noreply_cs(struct macrdna_client *cli, uint32_t seq)
{
	struct macrdna_lx_ioctl_req req = {
		.fd = DAEMON_FD,
		.cmd = (uint32_t)DRM_IOCTL_AMDGPU_CS,
	};
	struct macrdna_rpc_req rpc = {
		.op = MACRDNA_OP_LX_IOCTL,
		.flags = MACRDNA_FLAG_NOREPLY,
		.part0 = &req,
		.part0_len = sizeof(req),
		.part1 = &seq,
		.part1_len = sizeof(seq),
	};
	CHECK(macrdna_client_call_ex(cli, &rpc, NULL) == 0);
}

static void test_socketpair_fifo_16_noreply_before_ping(void)
{
	struct sp_server srv;
	struct macrdna_client *cli = NULL;
	sp_start(&srv, &cli);

	for (uint32_t i = 0; i < 16u; i++)
		send_sp_noreply_cs(cli, i);

	CHECK(macrdna_client_call(cli, MACRDNA_OP_PING, NULL, 0, NULL, 0) == 0);
	CHECK(srv.all_inline_same_thread);
	CHECK(srv.ping_saw_count == 16u);
	CHECK(srv.seq_count == 16u);
	for (uint32_t i = 0; i < 16u; i++)
		CHECK(srv.seq_log[i] == i);

	sp_stop(&srv, cli);
	printf("[PASS] socketpair_fifo_16_noreply_before_ping\n");
}

static void test_socketpair_noreply_failure_latches(void)
{
	struct sp_server srv;
	struct macrdna_client *cli = NULL;
	sp_start(&srv, &cli);

	srv.fail_next_err = -MACRDNA_LX_ECANCELED;
	send_sp_noreply_cs(cli, 1u);

	/* Subsequent NOREPLY op is dropped once latched_err is set. */
	send_sp_noreply_cs(cli, 2u);

	/* Next replying LX/SYNCOBJ op fails immediately with -MACRDNA_LX_ECANCELED. */
	struct macrdna_lx_ioctl_req wreq = {
		.fd = DAEMON_FD,
		.cmd = (uint32_t)DRM_IOCTL_SYNCOBJ_WAIT,
	};
	struct macrdna_lx_ioctl_resp wresp = {0};
	struct macrdna_rpc_req rpc = {
		.op = MACRDNA_OP_LX_IOCTL,
		.flags = MACRDNA_FLAG_ASYNC,
		.part0 = &wreq,
		.part0_len = sizeof(wreq),
	};
	struct macrdna_rpc_reply rep = {
		.part0 = (uint8_t *)&wresp,
		.part0_cap = sizeof(wresp),
	};
	CHECK(macrdna_client_call_ex(cli, &rpc, &rep) == 0);
	CHECK(rep.status == -MACRDNA_LX_ECANCELED);
	CHECK((rep.flags & MACRDNA_FLAG_ERR_LATCHED) != 0);
	CHECK(atomic_load(&srv.latched_err) == -MACRDNA_LX_ECANCELED);
	CHECK(srv.ioctl_calls == 1u);
	CHECK(srv.dropped_noreply == 1u);

	/* Teardown ops (munmap / close) must still succeed after conn->latched_err is set. */
	struct macrdna_lx_munmap_req mreq = {.handle = 1u};
	struct macrdna_rpc_req mrpc = {
		.op = MACRDNA_OP_LX_MUNMAP,
		.part0 = &mreq,
		.part0_len = sizeof(mreq),
	};
	struct macrdna_rpc_reply mrep = {0};
	CHECK(macrdna_client_call_ex(cli, &mrpc, &mrep) == 0);
	CHECK(mrep.status == 0);

	struct macrdna_lx_close_req creq = {.fd = DAEMON_FD};
	struct macrdna_rpc_req crpc = {
		.op = MACRDNA_OP_LX_CLOSE,
		.part0 = &creq,
		.part0_len = sizeof(creq),
	};
	struct macrdna_rpc_reply crep = {0};
	CHECK(macrdna_client_call_ex(cli, &crpc, &crep) == 0);
	CHECK(crep.status == 0);
	CHECK(srv.munmap_calls == 1u);
	CHECK(srv.close_calls == 1u);

	sp_stop(&srv, cli);
	printf("[PASS] socketpair_noreply_failure_latches\n");
}

static void test_socketpair_bounded_enomem_retry_succeeds(void)
{
	struct sp_server srv;
	struct macrdna_client *cli = NULL;
	sp_start(&srv, &cli);

	srv.enomem_inject_count = 3u;
	uint64_t t0 = monotonic_ns();
	send_sp_noreply_cs(cli, 42u);
	CHECK(macrdna_client_call(cli, MACRDNA_OP_PING, NULL, 0, NULL, 0) == 0);
	uint64_t elapsed_ms = (monotonic_ns() - t0) / 1000000ULL;

	CHECK(elapsed_ms <= 500ULL);
	CHECK(srv.enomem_attempts == 3u);
	CHECK(srv.ioctl_calls == 4u);
	CHECK(atomic_load(&srv.latched_err) == 0);
	CHECK(srv.seq_count == 1u && srv.seq_log[0] == 42u);

	sp_stop(&srv, cli);
	printf("[PASS] socketpair_bounded_enomem_retry_succeeds\n");
}

/* ------------------------------------------------------------------------- */
/* Part B: Full libmlg_drm + mlg_transport_macrdna client pipeline tests     */
/* ------------------------------------------------------------------------- */

struct mlg_mock_daemon {
	char sock_path[104];
	int listen_fd;
	pthread_t thread;
	atomic_int latched_err;
	atomic_uint cs_noreply_count;
	atomic_uint cs_replying_async_count;
	atomic_uint wait_replying_count;
	atomic_int fail_next_cs_err;
	atomic_int next_ioctl_rep_status;
	atomic_int next_ioctl_rep_result;
	atomic_uint enomem_inject;
	atomic_int next_open_fd;
	atomic_uint open_count;
	atomic_uint close_count;
};

static struct mlg_mock_daemon g_dmn = {.listen_fd = -1};

static void dmn_latch(int err)
{
	int val = (err < 0) ? err : -MACRDNA_LX_ECANCELED;
	int expected = 0;
	(void)atomic_compare_exchange_strong_explicit(&g_dmn.latched_err, &expected, val,
	                                              memory_order_acq_rel, memory_order_acquire);
}

static void dmn_on_request(struct macrdna_peer *peer, const struct macrdna_msg_hdr *hdr,
                           const uint8_t *payload, void *ctx)
{
	(void)ctx;

	int latched = atomic_load_explicit(&g_dmn.latched_err, memory_order_acquire);
	if (latched != 0 && test_is_lx_gpu_op(hdr->op)) {
		if (!(hdr->flags & MACRDNA_FLAG_NOREPLY)) {
			struct macrdna_reply_spec rs = {
				.op = hdr->op,
				.req_id = hdr->req_id,
				.flags = MACRDNA_FLAG_ERR_LATCHED,
				.status = latched,
			};
			(void)macrdna_peer_reply(peer, &rs);
		}
		return;
	}

	switch (hdr->op) {
	case MACRDNA_OP_PING:
		(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, 0, NULL, 0);
		return;
	case MACRDNA_OP_LX_OPEN: {
		int fd = atomic_fetch_add(&g_dmn.next_open_fd, 1);
		atomic_fetch_add(&g_dmn.open_count, 1u);
		struct macrdna_lx_open_resp resp = {.fd = fd};
		(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, 0, &resp, sizeof(resp));
		return;
	}
	case MACRDNA_OP_LX_CLOSE:
		atomic_fetch_add(&g_dmn.close_count, 1u);
		(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, 0, NULL, 0);
		return;
	case MACRDNA_OP_LX_MUNMAP:
		(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, 0, NULL, 0);
		return;
	case MACRDNA_OP_LX_IOCTL: {
		struct macrdna_lx_ioctl_req req;
		CHECK(hdr->payload_len >= sizeof(req));
		memcpy(&req, payload, sizeof(req));
		const void *frame = payload + sizeof(req);
		size_t frame_bytes = hdr->payload_len - sizeof(req);

		uint64_t out_bytes = 0;
		CHECK(mlg_lx_frame_check(frame, frame_bytes, req.cmd, &out_bytes) == 0);

		bool is_noreply = (hdr->flags & MACRDNA_FLAG_NOREPLY) != 0;
		bool is_async = (hdr->flags & MACRDNA_FLAG_ASYNC) != 0;
		if (req.cmd == (uint32_t)DRM_IOCTL_AMDGPU_CS) {
			if (is_noreply) {
				CHECK(!is_async);
				atomic_fetch_add(&g_dmn.cs_noreply_count, 1u);
			} else {
				CHECK(is_async);
				atomic_fetch_add(&g_dmn.cs_replying_async_count, 1u);
			}
		} else if (req.cmd == (uint32_t)DRM_IOCTL_SYNCOBJ_WAIT) {
			atomic_fetch_add(&g_dmn.wait_replying_count, 1u);
		}

		if (is_noreply) {
			uint64_t deadline_ns = monotonic_ns() + 50ULL * 1000000ULL;
			uint64_t backoff_us = 250ULL;
			int64_t result = 0;
			for (;;) {
				uint32_t inj = atomic_load(&g_dmn.enomem_inject);
				if (inj > 0 && atomic_compare_exchange_strong(&g_dmn.enomem_inject,
				                                              &inj, inj - 1u)) {
					result = -MACRDNA_LX_ENOMEM;
				} else {
					result = atomic_exchange(&g_dmn.fail_next_cs_err, 0);
					break;
				}
				uint64_t now_ns = monotonic_ns();
				if (now_ns >= deadline_ns)
					break;
				uint64_t rem_us = (deadline_ns - now_ns) / 1000ULL;
				if (rem_us == 0)
					break;
				uint64_t sleep_us = backoff_us < rem_us ? backoff_us : rem_us;
				usleep((useconds_t)sleep_us);
				if (backoff_us < 4000ULL)
					backoff_us *= 2ULL;
			}
			if (result < 0)
				dmn_latch((int)result);
			return;
		}

		uint64_t rcap = mlg_lx_reply_bytes(out_bytes);
		uint8_t *rbuf = (uint8_t *)calloc(1, (size_t)rcap);
		CHECK(rbuf != NULL);
		struct mlg_lx_reply rh = {
			.magic = MLG_LX_REPLY_MAGIC,
			.version = MLG_LX_VERSION,
			.header_bytes = sizeof(rh),
			.total_bytes = (uint32_t)rcap,
			.out_segments = 0,
			.result = 0,
		};
		const struct mlg_lx_frame *fhead = (const struct mlg_lx_frame *)frame;
		const struct mlg_lx_segment *segs =
			(const struct mlg_lx_segment *)((const uint8_t *)frame + sizeof(*fhead));
		for (uint32_t i = 0; i < fhead->nsegs; i++) {
			if (segs[i].dir & MLG_LX_SEG_OUT)
				rh.out_segments++;
		}
		int rep_status = atomic_exchange(&g_dmn.next_ioctl_rep_status, 0);
		if (rep_status != 0) {
			/* Simulate retryable RPC error without MACRDNA_FLAG_ERR_LATCHED. */
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, rep_status,
			                                NULL, 0);
			free(rbuf);
			return;
		}
		int rep_res = atomic_exchange(&g_dmn.next_ioctl_rep_result, 0);
		memcpy(rbuf, &rh, sizeof(rh));
		struct macrdna_lx_ioctl_resp resp = {.result = rep_res};
		struct macrdna_reply_spec rs = {
			.op = hdr->op,
			.req_id = hdr->req_id,
			.status = 0,
			.part0 = &resp,
			.part0_len = sizeof(resp),
			.part1 = rbuf,
			.part1_len = (uint32_t)rcap,
		};
		(void)macrdna_peer_reply(peer, &rs);
		free(rbuf);
		return;
	}
	default:
		(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, -MACRDNA_LX_ENOTTY,
		                                NULL, 0);
		return;
	}
}

static void *dmn_thread(void *unused)
{
	(void)unused;
	int fd = accept(g_dmn.listen_fd, NULL, NULL);
	if (fd >= 0) {
		static const struct macrdna_peer_callbacks cb = {.on_request = dmn_on_request};
		const struct macrdna_slab_ops slabs = {
			.va_to_slab = dummy_va_to_slab,
			.slab_fd = dummy_slab_fd,
		};
		(void)macrdna_peer_serve(fd, &slabs, &cb, NULL);
	}
	return NULL;
}

static void dmn_cleanup(void)
{
	if (g_dmn.sock_path[0] != '\0')
		(void)unlink(g_dmn.sock_path);
}

static void dmn_start(void)
{
	static bool cleanup_registered = false;
	atomic_store(&g_dmn.latched_err, 0);
	atomic_store(&g_dmn.cs_noreply_count, 0u);
	atomic_store(&g_dmn.cs_replying_async_count, 0u);
	atomic_store(&g_dmn.wait_replying_count, 0u);
	atomic_store(&g_dmn.fail_next_cs_err, 0);
	atomic_store(&g_dmn.next_ioctl_rep_status, 0);
	atomic_store(&g_dmn.next_ioctl_rep_result, 0);
	atomic_store(&g_dmn.enomem_inject, 0u);
	atomic_store(&g_dmn.next_open_fd, DAEMON_FD);
	atomic_store(&g_dmn.open_count, 0u);
	atomic_store(&g_dmn.close_count, 0u);

	snprintf(g_dmn.sock_path, sizeof(g_dmn.sock_path), "/tmp/macrdna_cs_batch_%d.sock",
	         (int)getpid());
	(void)unlink(g_dmn.sock_path);
	if (!cleanup_registered) {
		CHECK(atexit(dmn_cleanup) == 0);
		cleanup_registered = true;
	}
	g_dmn.listen_fd = macrdna_wire_listen_unix(g_dmn.sock_path, 4);
	CHECK(g_dmn.listen_fd >= 0);
	CHECK(setenv("MACRDNA_SOCKET", g_dmn.sock_path, 1) == 0);
	CHECK(pthread_create(&g_dmn.thread, NULL, dmn_thread, NULL) == 0);
}

static void dmn_stop(void)
{
	if (g_dmn.listen_fd >= 0) {
		close(g_dmn.listen_fd);
		g_dmn.listen_fd = -1;
	}
	CHECK(pthread_join(g_dmn.thread, NULL) == 0);
}

static void test_mlg_client_noreply_and_fallbacks(void)
{
	dmn_start();
	CHECK(unsetenv("MACRDNA_NOREPLY_CS") == 0);

	int fd = mlg_open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	CHECK(fd == DAEMON_FD);
	CHECK(macrdna_mlg_latched_error() == 0);

	/* 1. Plain CS (no WAIT_FOR_SUBMIT) uses NOREPLY. */
	struct drm_amdgpu_cs_chunk_ib ib = {
		.ip_type = AMDGPU_HW_IP_GFX,
		.ib_bytes = 64,
		.va_start = 0x100000ULL,
	};
	struct drm_amdgpu_cs_chunk plain_chunk = {
		.chunk_id = AMDGPU_CHUNK_ID_IB,
		.length_dw = sizeof(ib) / 4u,
		.chunk_data = (uint64_t)(uintptr_t)&ib,
	};
	uint64_t plain_ptrs[1] = {(uint64_t)(uintptr_t)&plain_chunk};
	union drm_amdgpu_cs cs;
	memset(&cs, 0, sizeof(cs));
	cs.in.ctx_id = 1;
	cs.in.num_chunks = 1;
	cs.in.chunks = (uint64_t)(uintptr_t)plain_ptrs;

	CHECK(mlg_ioctl_noreply(fd, DRM_IOCTL_AMDGPU_CS, &cs) == 0);

	/* Bounded -ENOMEM retry on NOREPLY succeeds without latching. */
	atomic_store(&g_dmn.enomem_inject, 2u);
	CHECK(mlg_ioctl_noreply(fd, DRM_IOCTL_AMDGPU_CS, &cs) == 0);

	/* Sync with daemon via a replying poll wait. */
	uint32_t handle = 1;
	struct drm_syncobj_wait wait_req = {
		.handles = (uint64_t)(uintptr_t)&handle,
		.count_handles = 1,
		.timeout_nsec = 0,
		.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL,
	};
	CHECK(mlg_ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &wait_req) == 0);
	CHECK(atomic_load(&g_dmn.cs_noreply_count) == 2u);
	CHECK(atomic_load(&g_dmn.cs_replying_async_count) == 0u);
	CHECK(atomic_load(&g_dmn.latched_err) == 0);
	CHECK(macrdna_mlg_latched_error() == 0);

	/* 2. CS with DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT must NOT be sent NOREPLY. */
	struct drm_amdgpu_cs_chunk_syncobj wait_ent = {
		.handle = 7,
		.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT,
		.point = 5,
	};
	struct drm_amdgpu_cs_chunk chunks[2] = {
		plain_chunk,
		{
			.chunk_id = AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_WAIT,
			.length_dw = sizeof(wait_ent) / 4u,
			.chunk_data = (uint64_t)(uintptr_t)&wait_ent,
		},
	};
	uint64_t wait_ptrs[2] = {
		(uint64_t)(uintptr_t)&chunks[0],
		(uint64_t)(uintptr_t)&chunks[1],
	};
	memset(&cs, 0, sizeof(cs));
	cs.in.ctx_id = 1;
	cs.in.num_chunks = 2;
	cs.in.chunks = (uint64_t)(uintptr_t)wait_ptrs;

	CHECK(mlg_ioctl_noreply(fd, DRM_IOCTL_AMDGPU_CS, &cs) == 0);
	CHECK(atomic_load(&g_dmn.cs_noreply_count) == 2u);
	CHECK(atomic_load(&g_dmn.cs_replying_async_count) == 1u);

	/* 3. MACRDNA_NOREPLY_CS=0 disables NOREPLY at runtime. */
	CHECK(setenv("MACRDNA_NOREPLY_CS", "0", 1) == 0);
	memset(&cs, 0, sizeof(cs));
	cs.in.ctx_id = 1;
	cs.in.num_chunks = 1;
	cs.in.chunks = (uint64_t)(uintptr_t)plain_ptrs;
	CHECK(mlg_ioctl_noreply(fd, DRM_IOCTL_AMDGPU_CS, &cs) == 0);
	CHECK(atomic_load(&g_dmn.cs_noreply_count) == 2u);
	CHECK(atomic_load(&g_dmn.cs_replying_async_count) == 2u);
	CHECK(unsetenv("MACRDNA_NOREPLY_CS") == 0);

	/* 4. Retryable -MACRDNA_LX_EAGAIN (both rep.status without FLAG_ERR_LATCHED
	 * and resp.result) must NOT latch macrdna_mlg_latched_error(). */
	atomic_store(&g_dmn.next_ioctl_rep_status, -MACRDNA_LX_EAGAIN);
	errno = 0;
	CHECK(mlg_ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &wait_req) == -1);
	CHECK(mlg_last_linux_errno() == MACRDNA_LX_EAGAIN);
	CHECK(macrdna_mlg_latched_error() == 0);

	atomic_store(&g_dmn.next_ioctl_rep_result, -MACRDNA_LX_EAGAIN);
	errno = 0;
	CHECK(mlg_ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &wait_req) == -1);
	CHECK(mlg_last_linux_errno() == MACRDNA_LX_EAGAIN);
	CHECK(macrdna_mlg_latched_error() == 0);

	/* 5. Unaligned frame pointer to macrdna_mlg_ioctl_noreply() must run cleanly under UBSan. */
	union drm_amdgpu_cs cs_unaligned;
	memset(&cs_unaligned, 0, sizeof(cs_unaligned));
	cs_unaligned.in.ctx_id = 1;
	uint8_t unaligned_storage[sizeof(struct mlg_lx_frame) + sizeof(struct mlg_lx_segment) +
	                          sizeof(cs_unaligned) + 1u];
	memset(unaligned_storage, 0, sizeof(unaligned_storage));
	uint8_t *uframe = unaligned_storage + 1u;
	struct mlg_lx_frame uhead = {
		.magic = MLG_LX_FRAME_MAGIC,
		.version = MLG_LX_VERSION,
		.header_bytes = sizeof(uhead),
		.total_bytes = sizeof(uhead) + sizeof(struct mlg_lx_segment) + sizeof(cs_unaligned),
		.cmd = (uint32_t)DRM_IOCTL_AMDGPU_CS,
		.arg = (uint64_t)(uintptr_t)&cs_unaligned,
		.nsegs = 1u,
	};
	struct mlg_lx_segment useg = {
		.va = (uint64_t)(uintptr_t)&cs_unaligned,
		.size = sizeof(cs_unaligned),
		.dir = MLG_LX_SEG_IN | MLG_LX_SEG_OUT,
		.data_offset = sizeof(uhead) + sizeof(struct mlg_lx_segment),
	};
	memcpy(uframe, &uhead, sizeof(uhead));
	memcpy(uframe + sizeof(uhead), &useg, sizeof(useg));
	memcpy(uframe + sizeof(uhead) + sizeof(useg), &cs_unaligned, sizeof(cs_unaligned));
	CHECK(macrdna_mlg_ioctl_noreply(fd, (uint32_t)DRM_IOCTL_AMDGPU_CS, uframe,
	                                uhead.total_bytes) == 0);
	CHECK(mlg_ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &wait_req) == 0);
	CHECK(atomic_load(&g_dmn.cs_noreply_count) == 3u);
	CHECK(macrdna_mlg_latched_error() == 0);

	/* 6. Failing NOREPLY CS latches error on daemon and client on next replying op. */
	atomic_store(&g_dmn.fail_next_cs_err, -MACRDNA_LX_ECANCELED);
	CHECK(mlg_ioctl_noreply(fd, DRM_IOCTL_AMDGPU_CS, &cs) == 0);

	errno = 0;
	CHECK(mlg_ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &wait_req) == -1);
	CHECK(mlg_last_linux_errno() == MACRDNA_LX_ECANCELED);
	CHECK(errno == mlg_errno_from_linux(MACRDNA_LX_ECANCELED));
	CHECK(atomic_load(&g_dmn.latched_err) == -MACRDNA_LX_ECANCELED);
	CHECK(macrdna_mlg_latched_error() == -MACRDNA_LX_ECANCELED);

	/* Subsequent mlg_ioctl_noreply / macrdna_mlg_ioctl_noreply reflects the latched error. */
	errno = 0;
	CHECK(mlg_ioctl_noreply(fd, DRM_IOCTL_AMDGPU_CS, &cs) == -1);
	CHECK(mlg_last_linux_errno() == MACRDNA_LX_ECANCELED);
	uint8_t dummy_frame[sizeof(struct mlg_lx_frame)] = {0};
	CHECK(macrdna_mlg_ioctl_noreply(fd, (uint32_t)DRM_IOCTL_AMDGPU_CS, dummy_frame,
	                                sizeof(dummy_frame)) == -MACRDNA_LX_ECANCELED);

	/* Closing untracked/exported fds while latched must NOT clear latched err or g_session. */
	CHECK(mlg_close(999) == 0);
	CHECK(macrdna_mlg_latched_error() == -MACRDNA_LX_ECANCELED);
	errno = 0;
	CHECK(mlg_ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &wait_req) == -1);
	CHECK(mlg_last_linux_errno() == MACRDNA_LX_ECANCELED);
	CHECK(macrdna_mlg_latched_error() == -MACRDNA_LX_ECANCELED);

	/* Closing the last tracked macrdna_open() fd resets g_latched_err and g_session. */
	CHECK(mlg_close(fd) == 0);
	CHECK(macrdna_mlg_latched_error() == 0);
	dmn_stop();

	/* 7. Same-process recovery: new mlg_open() after latched error establishes fresh client. */
	dmn_start();
	int fd2 = mlg_open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	CHECK(fd2 == DAEMON_FD);
	CHECK(macrdna_mlg_latched_error() == 0);
	CHECK(mlg_ioctl_noreply(fd2, DRM_IOCTL_AMDGPU_CS, &cs) == 0);
	CHECK(mlg_ioctl(fd2, DRM_IOCTL_SYNCOBJ_WAIT, &wait_req) == 0);
	CHECK(atomic_load(&g_dmn.cs_noreply_count) == 1u);
	/* Force clean disconnect at close so dmn_thread exits before pthread_join. */
	atomic_store(&g_dmn.fail_next_cs_err, -MACRDNA_LX_ECANCELED);
	CHECK(mlg_ioctl_noreply(fd2, DRM_IOCTL_AMDGPU_CS, &cs) == 0);
	CHECK(mlg_ioctl(fd2, DRM_IOCTL_SYNCOBJ_WAIT, &wait_req) == -1);
	CHECK(mlg_close(fd2) == 0);
	CHECK(macrdna_mlg_latched_error() == 0);
	dmn_stop();

	printf("[PASS] mlg_client_noreply_and_fallbacks\n");
}

static void test_sync_watch_allows_session_recovery(void)
{
	dmn_start();

	int fd1 = mlg_open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	CHECK(fd1 == DAEMON_FD);

	/* Arm sync_file watcher: opens internal g_sync.dev (fd = DAEMON_FD + 1)
	 * which must NOT be counted as a caller-owned fd blocking recovery. */
	int p1[2] = {-1, -1};
	CHECK(pipe(p1) == 0);
	CHECK(macrdna_mlg_sync_file_watch(77, p1[1], 1000000000ULL) == 0);
	uint8_t byte = 0;
	CHECK(read(p1[0], &byte, 1) == 1 && byte == 1u);
	close(p1[0]);
	CHECK(atomic_load(&g_dmn.open_count) == 2u);

	/* Trigger NOREPLY CS error latch. */
	union drm_amdgpu_cs cs;
	memset(&cs, 0, sizeof(cs));
	cs.in.ctx_id = 1;
	uint32_t dummy_handle = 1;
	struct drm_syncobj_wait wait_req = {
		.handles = (uintptr_t)&dummy_handle,
		.count_handles = 1,
	};
	atomic_store(&g_dmn.fail_next_cs_err, -MACRDNA_LX_ECANCELED);
	CHECK(mlg_ioctl_noreply(fd1, DRM_IOCTL_AMDGPU_CS, &cs) == 0);
	CHECK(mlg_ioctl(fd1, DRM_IOCTL_SYNCOBJ_WAIT, &wait_req) == -1);
	CHECK(macrdna_mlg_latched_error() == -MACRDNA_LX_ECANCELED);

	/* Closing the caller-owned fd must close g_sync.dev and reset g_session/g_latched_err. */
	CHECK(mlg_close(fd1) == 0);
	CHECK(macrdna_mlg_latched_error() == 0);
	CHECK(atomic_load(&g_dmn.close_count) == 2u);
	dmn_stop();

	/* Reconnect on a fresh daemon session and verify sync_file_watch reopens cleanly. */
	dmn_start();
	int fd2 = mlg_open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	CHECK(fd2 == DAEMON_FD);
	int p2[2] = {-1, -1};
	CHECK(pipe(p2) == 0);
	CHECK(macrdna_mlg_sync_file_watch(88, p2[1], 1000000000ULL) == 0);
	byte = 0;
	CHECK(read(p2[0], &byte, 1) == 1 && byte == 1u);
	close(p2[0]);
	CHECK(atomic_load(&g_dmn.open_count) == 2u);

	/* Force clean teardown via latch + close so dmn_thread exits cleanly. */
	atomic_store(&g_dmn.fail_next_cs_err, -MACRDNA_LX_ECANCELED);
	CHECK(mlg_ioctl_noreply(fd2, DRM_IOCTL_AMDGPU_CS, &cs) == 0);
	CHECK(mlg_ioctl(fd2, DRM_IOCTL_SYNCOBJ_WAIT, &wait_req) == -1);
	CHECK(mlg_close(fd2) == 0);
	CHECK(macrdna_mlg_latched_error() == 0);
	CHECK(atomic_load(&g_dmn.close_count) == 2u);
	dmn_stop();

	printf("[PASS] sync_watch_allows_session_recovery\n");
}

int main(void)
{
	test_socketpair_fifo_16_noreply_before_ping();
	test_socketpair_noreply_failure_latches();
	test_socketpair_bounded_enomem_retry_succeeds();
	test_mlg_client_noreply_and_fallbacks();
	test_sync_watch_allows_session_recovery();
	return 0;
}
