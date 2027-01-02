/*
 * macrdna Stage 1b: macrdnad.c
 *
 * Persistent zero-SIP userspace AMD RDNA 4 runtime daemon.
 * Owns stock Apple-signed TinyGPU.app (via tinygpu_bridge) and upstream
 * Linux amdgpu + amdkfd + DRM/TTM (via libmacamgdu-macrdna.a), and serves
 * macOS client processes over a Unix domain socket with zero-copy DART
 * slab shared memory (SCM_RIGHTS).
 */

#include "macrdna_gpu_host.h"
#include "macrdna_kfd_sysfs.h"
#include "macrdna_fault_journal.h"
#include "macrdna_power_config.h"
#include "macrdna_recovery_gate.h"
#include "macrdna_slab_pool.h"
#include "macrdna_wire.h"
#include "macrdnad_device.h"
#include "macrdnad_hsa.h"
#include "macrdnad_power.h"
#include "macrdnad_display.h"
#include "macrdnad_gaming.h"
#include "tinygpu_bridge.h"

#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <rt/drm_info.h>
#include <rt/lx_abi.h>
#include <rt/lx_files.h>
#include <rt/lx_timing.h>

#define MACRDNA_SYNTH_HDP_HANDLE 0xC1D3484450000001ULL

#ifndef MACRDNA_VERSION
#define MACRDNA_VERSION "unknown"
#endif
#ifndef MACRDNA_BUILD_ID
#define MACRDNA_BUILD_ID "unknown"
#endif
#define MACRDNA_KFD_MMAP_TYPE_MASK (0x3ULL << 62)
#define MACRDNA_KFD_MMAP_TYPE_MMIO (0x0ULL << 62)
#define MACRDNA_DRM_IOCTL_AMDGPU_CS 0xc0186444u

MACRDNA_STATIC_ASSERT(MACRDNA_SLAB_MAX_SLABS <= MACRDNA_MAX_WIRE_SLABS,
		     "MACRDNA_SLAB_MAX_SLABS must not exceed MACRDNA_MAX_WIRE_SLABS");

/* ------------------------------------------------------------------------- */
/* Global daemon state                                                       */
/* ------------------------------------------------------------------------- */

static struct pci_dev     *g_pdev = NULL;
static struct rt_drm_info *g_drm_info = NULL;
static pthread_mutex_t     g_drm_info_lock = PTHREAD_MUTEX_INITIALIZER;
static struct macrdnad_power *g_power = NULL;
static struct macrdnad_display *g_display = NULL;
static uint64_t g_dart_ceiling_bytes = 0;
static uint64_t            g_start_ns = 0;
static int                 g_listen_fd = -1;
static int                 g_lock_fd = -1;
static char                g_lock_path[PATH_MAX];
static int                 g_stop_pipe[2] = { -1, -1 };
static int g_diag_pipe[2] = {-1, -1};
static char                g_sock_path[256] = MACRDNA_DEFAULT_SOCK_PATH;
static atomic_bool         g_stopping = false;
static volatile sig_atomic_t g_dump_diag = 0;
static atomic_uint_fast64_t g_vm_fault_count = 0;

#define MACRDNA_TELEMETRY_CACHE_NS (250ULL * 1000000ULL)

struct macrdna_sensor_cache {
	uint64_t                     timestamp_ns;
	bool                         valid;
	struct macrdna_telemetry_resp snapshot;
};

static struct macrdna_sensor_cache g_sensor_cache = {0};

static uint64_t monotonic_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* Matches Linux UAPI drm/amdgpu_drm.h query IDs and memory_info layout */
#define MACRDNA_AMDGPU_INFO_MEMORY            0x19u
#define MACRDNA_AMDGPU_INFO_SENSOR            0x1Du
#define MACRDNA_AMDGPU_SENSOR_GFX_SCLK        0x1u
#define MACRDNA_AMDGPU_SENSOR_GFX_MCLK        0x2u
#define MACRDNA_AMDGPU_SENSOR_GPU_TEMP        0x3u
#define MACRDNA_AMDGPU_SENSOR_GPU_LOAD        0x4u
#define MACRDNA_AMDGPU_SENSOR_GPU_AVG_POWER   0x5u
#define MACRDNA_AMDGPU_SENSOR_VDDGFX          0x7u
#define MACRDNA_AMDGPU_SENSOR_GPU_INPUT_POWER 0xCu

struct macrdna_amdgpu_heap_info {
	uint64_t total_heap_size;
	uint64_t usable_heap_size;
	uint64_t heap_usage;
	uint64_t max_allocation;
};

struct macrdna_amdgpu_memory_info {
	struct macrdna_amdgpu_heap_info vram;
	struct macrdna_amdgpu_heap_info cpu_accessible_vram;
	struct macrdna_amdgpu_heap_info gtt;
};

struct macrdna_fd_journal {
	struct macrdna_fd_journal *next;
	int fd;
	uint32_t pasid;
	struct macrdna_fault_journal *journal;
};

struct macrdna_conn {
	struct macrdna_conn       *next;
	int                       initial_fd;
	struct macrdna_peer       *peer;
	pid_t                     peer_pid;
	char                      peer_comm[32];
	struct rt_lx_client      *lx;
	struct macrdna_hsa_client *hsa;
	pthread_mutex_t           lx_lock;
	struct macrdna_fd_journal *fd_journals; /* protected by g_conns_lock */
	uint64_t connected_ns;
	atomic_uint_fast64_t ioctl_count;
	atomic_uint_fast64_t cs_count;
	atomic_int latched_err;
	atomic_bool               closed;
	atomic_bool               has_gpu_session;
	atomic_bool has_bar_map;
	pthread_t                 thread;
};

static bool is_lx_gpu_op(uint16_t op)
{
	switch (op) {
	case MACRDNA_OP_LX_OPEN:
	case MACRDNA_OP_LX_IOCTL:
	case MACRDNA_OP_LX_MMAP:
	case MACRDNA_OP_LX_MMAP_COMMIT:
	case MACRDNA_OP_LX_BAR_RW:
	case MACRDNA_OP_LX_KFD_TOPOLOGY:
	case MACRDNA_OP_LX_SCANOUT:
		return true;
	case MACRDNA_OP_LX_CLOSE:
	case MACRDNA_OP_LX_MUNMAP:
	case MACRDNA_OP_HSA_BO_FREE:
	case MACRDNA_OP_HSA_QUEUE_DESTROY:
	case MACRDNA_OP_HSA_EVENT_DESTROY:
		return false;
	default:
		return op >= MACRDNA_OP_HSA_INFO && op < MACRDNA_OP_IMPORT_IOSURF;
	}
}

static void latch_conn_err(struct macrdna_conn *conn, int err)
{
	int val = (err < 0) ? err : -MACRDNA_LX_ECANCELED;
	int expected = 0;
	if (atomic_compare_exchange_strong_explicit(&conn->latched_err, &expected, val,
	                                            memory_order_acq_rel, memory_order_acquire)) {
		fprintf(stderr, "[macrdnad] client pid=%d (%s): latched async error %d\n",
		        (int)conn->peer_pid, conn->peer_comm, val);
	}
}

static void conn_mark_bar_mapped(struct macrdna_conn *conn)
{
	if (!conn)
		return;
	if (!atomic_exchange_explicit(&conn->has_bar_map, true, memory_order_acq_rel))
		macrdna_recovery_gate_bar_client_acquire();
}

static pthread_mutex_t    g_conns_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t     g_conns_cv   = PTHREAD_COND_INITIALIZER;
static struct macrdna_conn *g_conns     = NULL;
static unsigned int       g_conn_count = 0;
#define MACRDNAD_MAX_CONNS 128u

static void stop_signal_handler(int sig)
{
	(void)sig;
	int saved_errno = errno;
	atomic_store(&g_stopping, true);
	if (g_stop_pipe[1] >= 0) {
		char b = 1;
		ssize_t r = write(g_stop_pipe[1], &b, 1);
		(void)r;
	}
	errno = saved_errno;
}

static void diag_signal_handler(int sig)
{
	(void)sig;
	int saved_errno = errno;
	g_dump_diag = 1;
	if (g_diag_pipe[1] >= 0) {
		char b = 1;
		ssize_t r = write(g_diag_pipe[1], &b, 1);
		(void)r;
	}
	errno = saved_errno;
}

/* ------------------------------------------------------------------------- */
/* DART Slab Pool adapter & macrdna Wire reply helper                         */
/* ------------------------------------------------------------------------- */

static int dart_va_to_slab(void *ctx, const void *va,
			   uint32_t *slab_id, uint64_t *slab_off, uint64_t *slab_rem)
{
	(void)ctx;
	return macrdna_bridge_va_to_slab(va, slab_id, slab_off, slab_rem);
}

static int dart_slab_fd(void *ctx, uint32_t slab_id, size_t *slab_size)
{
	(void)ctx;
	return macrdna_bridge_slab_fd(slab_id, slab_size);
}

static const struct macrdna_slab_ops g_dart_slabs = {
	.ctx        = NULL,
	.va_to_slab = dart_va_to_slab,
	.slab_fd    = dart_slab_fd,
};

/* ------------------------------------------------------------------------- */
/* Lazy rt_lx_client creation per connection                                 */
/* ------------------------------------------------------------------------- */

static struct rt_lx_client *ensure_lx_client(struct macrdna_conn *conn, int *err_out)
{
	pthread_mutex_lock(&conn->lx_lock);
	if (!conn->lx) {
		int r = rt_lx_client_create(g_pdev, (int)conn->peer_pid,
					    conn->peer_comm[0] ? conn->peer_comm : "macrdna-client",
					    &conn->lx);
		if (r != 0) {
			if (err_out)
				*err_out = r;
			pthread_mutex_unlock(&conn->lx_lock);
			return NULL;
		}
		macrdnad_display_attach_client(g_display, conn->lx);
		atomic_store_explicit(&conn->has_gpu_session, true, memory_order_release);
		fprintf(stderr, "[macrdnad] client pid=%d (%s): created rt_lx_client\n",
			(int)conn->peer_pid, conn->peer_comm);
	}
	struct rt_lx_client *lx = conn->lx;
	pthread_mutex_unlock(&conn->lx_lock);
	if (err_out)
		*err_out = 0;
	return lx;
}

/* ------------------------------------------------------------------------- */
/* Async completion callbacks (run on rt_lx worker threads)                  */
/* ------------------------------------------------------------------------- */

static void fd_journal_free_list(struct macrdna_fd_journal *head)
{
	while (head) {
		struct macrdna_fd_journal *next = head->next;
		macrdna_fault_journal_destroy(head->journal);
		free(head);
		head = next;
	}
}

static void conn_remove_fd_journal_locked(struct macrdna_conn *conn, int fd,
                                          struct macrdna_fd_journal **detached_io)
{
	for (struct macrdna_fd_journal **link = &conn->fd_journals; *link;) {
		struct macrdna_fd_journal *e = *link;
		if (e->fd == fd) {
			*link = e->next;
			e->next = *detached_io;
			*detached_io = e;
		} else {
			link = &e->next;
		}
	}
}

static void conns_evict_pasid_locked(uint32_t pasid, struct macrdna_fd_journal **detached_io)
{
	if (pasid == 0u)
		return;
	for (struct macrdna_conn *c = g_conns; c; c = c->next) {
		for (struct macrdna_fd_journal **link = &c->fd_journals; *link;) {
			struct macrdna_fd_journal *e = *link;
			if (e->pasid == pasid) {
				*link = e->next;
				e->next = *detached_io;
				*detached_io = e;
			} else {
				link = &e->next;
			}
		}
	}
}

static void record_ioctl_fault_events(struct macrdna_conn *conn, int fd,
                                      const struct macrdna_fault_gem_va_info *va_info,
                                      bool has_va_info, const struct macrdna_fault_cs_info *cs_info,
                                      bool has_cs_info, const void *reply_frame, size_t reply_len)
{
	if (!conn || fd < 0 || (!has_va_info && !has_cs_info))
		return;

	bool record_va = false;
	bool is_map = false;
	if (has_va_info)
		record_va = macrdna_fault_va_op_is_map(va_info->operation, &is_map);

	uint64_t seq = 0ULL;
	if (has_cs_info)
		seq = macrdna_fault_decode_cs_reply_seq(cs_info, reply_frame, reply_len);

	if (!record_va && !has_cs_info)
		return;

	pthread_mutex_lock(&g_conns_lock);
	struct macrdna_fault_journal *j = NULL;
	for (struct macrdna_fd_journal *e = conn->fd_journals; e; e = e->next) {
		if (e->fd == fd) {
			j = e->journal;
			break;
		}
	}
	if (j) {
		if (record_va)
			macrdna_fault_journal_record_va(j, va_info->va_address, va_info->map_size,
			                                is_map);
		if (has_cs_info)
			macrdna_fault_journal_record_cs(j, cs_info->ctx_id, cs_info->ip_type, seq);
	}
	pthread_mutex_unlock(&g_conns_lock);
}

static void on_gmc12_vm_fault(uint64_t addr, uint32_t pasid, uint32_t vmid, uint32_t client_id,
                              uint32_t ring_id, uint32_t status, bool write_fault)
{
	atomic_fetch_add_explicit(&g_vm_fault_count, 1, memory_order_relaxed);

	struct macrdna_conn *match_conn = NULL;
	struct macrdna_fd_journal *match_entry = NULL;
	unsigned int match_count = 0u;
	pid_t match_pid = 0;
	int match_fd = -1;
	char match_comm[32];
	char summary[512];
	match_comm[0] = '\0';
	summary[0] = '\0';

	pthread_mutex_lock(&g_conns_lock);
	if (pasid != 0u) {
		for (struct macrdna_conn *c = g_conns; c; c = c->next) {
			if (atomic_load_explicit(&c->closed, memory_order_acquire))
				continue;
			if (!atomic_load_explicit(&c->has_gpu_session, memory_order_acquire))
				continue;
			for (struct macrdna_fd_journal *e = c->fd_journals; e; e = e->next) {
				if (e->pasid == pasid) {
					match_count++;
					match_conn = c;
					match_entry = e;
				}
			}
		}
		if (match_count == 1u && match_conn != NULL && match_entry != NULL) {
			match_pid = match_conn->peer_pid;
			match_fd = match_entry->fd;
			snprintf(match_comm, sizeof(match_comm), "%s", match_conn->peer_comm);
			(void)macrdna_fault_journal_lookup(match_entry->journal, addr, summary,
			                                   sizeof(summary));
			latch_conn_err(match_conn, -MACRDNA_LX_ECANCELED);
		}
	}
	pthread_mutex_unlock(&g_conns_lock);

	if (pasid != 0u && match_count == 1u) {
		fprintf(stderr,
		        "[macrdnad] VM_FAULT pasid=%u pid=%d (%s) fd=%d addr=0x%llx vmid=%u "
		        "client_id=%u ring=%u write=%d status=0x%x %s\n",
		        pasid, (int)match_pid, match_comm, match_fd, (unsigned long long)addr, vmid,
		        client_id, ring_id, write_fault ? 1 : 0, status, summary);
	} else {
		fprintf(stderr,
		        "[macrdnad] VM_FAULT unattributed pasid=%u addr=0x%llx vmid=%u "
		        "client_id=%u ring=%u write=%d status=0x%x matches=%u\n",
		        pasid, (unsigned long long)addr, vmid, client_id, ring_id,
		        write_fault ? 1 : 0, status, match_count);
	}
	fflush(stderr);
}

struct async_op_ctx {
	struct macrdna_conn *conn;
	struct macrdna_peer  *peer;
	struct rt_lx_client *lx;
	uint16_t             op;
	uint32_t             req_id;
	uint32_t open_dev;
	int close_fd;
	int ioctl_fd;
	uint64_t             mmap_offset;
	uint64_t             mmap_length;
	struct macrdnad_gaming_info_target
		gaming_info; /* AMDGPU_INFO result to clamp; query 0 when none */
	struct macrdna_fault_gem_va_info va_info;
	struct macrdna_fault_cs_info cs_info;
	bool has_va_info;
	bool has_cs_info;
};

static void on_lx_open_done(void *vctx, uint64_t token, int64_t result,
			    const void *rbuf, size_t reply_bytes)
{
	struct async_op_ctx *ctx = (struct async_op_ctx *)vctx;
	(void)token;
	(void)rbuf;
	(void)reply_bytes;

	if (result < 0) {
		(void)macrdna_peer_reply_simple(ctx->peer, ctx->op, ctx->req_id, (int32_t)result, NULL, 0);
	} else {
		struct macrdna_lx_open_resp resp = { .fd = (int32_t)result, .reserved = 0 };
		if ((ctx->open_dev == MLG_LX_DEV_RENDER || ctx->open_dev == MLG_LX_DEV_PRIMARY) &&
		    ctx->conn && resp.fd >= 0) {
			uint32_t pasid = rt_lx_client_pasid(ctx->lx, resp.fd);
			struct macrdna_fd_journal *entry =
				(struct macrdna_fd_journal *)calloc(1, sizeof(*entry));
			struct macrdna_fault_journal *j =
				entry ? macrdna_fault_journal_create() : NULL;
			if (entry && j) {
				macrdna_fault_journal_set_pasid(j, pasid);
				entry->fd = resp.fd;
				entry->pasid = pasid;
				entry->journal = j;
				struct macrdna_fd_journal *evicted = NULL;
				pthread_mutex_lock(&g_conns_lock);
				if (pasid != 0u)
					conns_evict_pasid_locked(pasid, &evicted);
				conn_remove_fd_journal_locked(ctx->conn, resp.fd, &evicted);
				entry->next = ctx->conn->fd_journals;
				ctx->conn->fd_journals = entry;
				pthread_mutex_unlock(&g_conns_lock);
				fd_journal_free_list(evicted);
			} else {
				macrdna_fault_journal_destroy(j);
				free(entry);
			}
		}
		(void)macrdna_peer_reply_simple(ctx->peer, ctx->op, ctx->req_id, 0, &resp, sizeof(resp));
	}
	free(ctx);
}

static void on_lx_close_done(void *vctx, uint64_t token, int64_t result, const void *rbuf,
                             size_t reply_bytes)
{
	struct async_op_ctx *ctx = (struct async_op_ctx *)vctx;
	(void)token;
	(void)rbuf;
	(void)reply_bytes;

	if (ctx->conn && ctx->close_fd >= 0) {
		struct macrdna_fd_journal *detached = NULL;
		pthread_mutex_lock(&g_conns_lock);
		conn_remove_fd_journal_locked(ctx->conn, ctx->close_fd, &detached);
		pthread_mutex_unlock(&g_conns_lock);
		fd_journal_free_list(detached);
	}
	(void)macrdna_peer_reply_simple(ctx->peer, ctx->op, ctx->req_id, (int32_t)result, NULL, 0);
	free(ctx);
}

static void on_lx_simple_done(void *vctx, uint64_t token, int64_t result,
			      const void *rbuf, size_t reply_bytes)
{
	struct async_op_ctx *ctx = (struct async_op_ctx *)vctx;
	(void)token;
	(void)rbuf;
	(void)reply_bytes;

	(void)macrdna_peer_reply_simple(ctx->peer, ctx->op, ctx->req_id, (int32_t)result, NULL, 0);
	free(ctx);
}

static void on_lx_ioctl_done(void *vctx, uint64_t token, int64_t result,
			     const void *rbuf, size_t reply_bytes)
{
	struct async_op_ctx *ctx = (struct async_op_ctx *)vctx;
	uint8_t stack_buf[4096];
	uint8_t *kept_buf = NULL;
	const void *out_ptr = rbuf;
	size_t out_len = reply_bytes;

	if (!rbuf && reply_bytes > 0) {
		uint8_t *dst = NULL;
		if (reply_bytes <= sizeof(stack_buf)) {
			dst = stack_buf;
		} else {
			kept_buf = (uint8_t *)malloc(reply_bytes);
			dst = kept_buf;
		}
		if (!dst) {
			(void)macrdna_peer_reply_simple(ctx->peer, ctx->op, ctx->req_id, -MACRDNA_LX_ENOMEM, NULL, 0);
			free(ctx);
			return;
		}
		int r = rt_lx_result(ctx->lx, token, dst, reply_bytes, &out_len, &result);
		if (r != 0) {
			free(kept_buf);
			(void)macrdna_peer_reply_simple(ctx->peer, ctx->op, ctx->req_id, r, NULL, 0);
			free(ctx);
			return;
		}
		out_ptr = dst;
	}

	if (out_len > MACRDNA_MAX_PAYLOAD_BYTES - sizeof(struct macrdna_lx_ioctl_resp)) {
		free(kept_buf);
		(void)macrdna_peer_reply_simple(ctx->peer, ctx->op, ctx->req_id,
					       -MACRDNA_LX_E2BIG, NULL, 0);
		free(ctx);
		return;
	}

	if (result == 0) {
		record_ioctl_fault_events(ctx->conn, ctx->ioctl_fd, &ctx->va_info, ctx->has_va_info,
		                          &ctx->cs_info, ctx->has_cs_info, out_ptr, out_len);
	}

	if (result == 0 && ctx->gaming_info.query != 0 && out_ptr && out_len > 0) {
		/* The transport owns rbuf: clamp a private writable copy. */
		uint8_t *clamp_buf = (out_ptr == stack_buf) ? stack_buf : kept_buf;
		if (!clamp_buf) {
			kept_buf = (uint8_t *)malloc(out_len);
			if (!kept_buf) {
				(void)macrdna_peer_reply_simple(ctx->peer, ctx->op, ctx->req_id,
				                                -MACRDNA_LX_ENOMEM, NULL, 0);
				free(ctx);
				return;
			}
			memcpy(kept_buf, out_ptr, out_len);
			clamp_buf = kept_buf;
			out_ptr = kept_buf;
		}
		struct macrdna_bridge_stats bst;
		macrdna_bridge_get_stats(&bst);
		(void)macrdnad_gaming_clamp_info_reply(&ctx->gaming_info, clamp_buf, out_len,
		                                       g_dart_ceiling_bytes, bst.dart_used_bytes);
	}

	struct macrdna_lx_ioctl_resp resp = { .result = result };
	struct macrdna_reply_spec rs = {
		.op        = ctx->op,
		.req_id    = ctx->req_id,
		.status    = 0,
		.part0     = &resp,
		.part0_len = sizeof(resp),
		.part1     = out_len > 0 ? out_ptr : NULL,
		.part1_len = (uint32_t)out_len,
	};
	int32_t sr = macrdna_peer_reply(ctx->peer, &rs);
	if (sr != 0)
		(void)macrdna_peer_reply_simple(ctx->peer, ctx->op, ctx->req_id, sr, NULL, 0);
	free(kept_buf);
	free(ctx);
}

static int collect_mmap_range(void *arg, uint32_t backing, uint32_t bar,
			      uint64_t addr, uint64_t bytes)
{
	return macrdna_extents_add((struct macrdna_extents *)arg, backing, bar, addr, bytes);
}

static void on_lx_mmap_done(void *vctx, uint64_t token, int64_t result,
			    const void *rbuf, size_t reply_bytes)
{
	struct async_op_ctx *ctx = (struct async_op_ctx *)vctx;
	(void)token;

	if (result < 0) {
		/*
		 * Upstream kfd_mmio_mmap() assumes 4 KiB pages and rejects 16 KiB
		 * Apple Silicon pages. Fall back to our verified BAR5 HDP remap
		 * extent when the caller requested KFD_MMAP_TYPE_MMIO | gpu_id.
		 */
		if ((ctx->mmap_offset & MACRDNA_KFD_MMAP_TYPE_MASK) == MACRDNA_KFD_MMAP_TYPE_MMIO &&
		    ((ctx->mmap_offset >> 46) & 0xFFFFu) != 0) {
			uint32_t hbar = 0;
			uint64_t hoff = 0, hbytes = 0;
			if (macrdnad_device_get_hdp_flush(&hbar, &hoff, &hbytes) == 0 &&
			    ctx->mmap_length > 0 && ctx->mmap_length <= hbytes) {
				struct macrdna_lx_mmap_resp resp = {
					.handle   = MACRDNA_SYNTH_HDP_HANDLE,
					.length   = ctx->mmap_length,
					.backing  = MACRDNA_RANGE_BAR,
					.cache    = RT_LX_CACHE_UNCACHED,
					.reserved = 0,
					.nextents = 1,
				};
				struct macrdna_mmap_extent ext = {
					.backing     = MACRDNA_RANGE_BAR,
					.slab_or_bar = hbar,
					.offset      = hoff,
					.bytes       = ctx->mmap_length,
				};
				struct macrdna_reply_spec rs = {
					.op        = ctx->op,
					.req_id    = ctx->req_id,
					.status    = 0,
					.part0     = &resp,
					.part0_len = sizeof(resp),
					.part1     = &ext,
					.part1_len = sizeof(ext),
				};
				if (macrdna_peer_reply(ctx->peer, &rs) == 0)
					conn_mark_bar_mapped(ctx->conn);
				free(ctx);
				return;
			}
		}
		(void)macrdna_peer_reply_simple(ctx->peer, ctx->op, ctx->req_id, (int32_t)result, NULL, 0);
		free(ctx);
		return;
	}
	if (!rbuf || reply_bytes < MLG_LX_OP_MMAP_WORDS * sizeof(uint64_t)) {
		(void)macrdna_peer_reply_simple(ctx->peer, ctx->op, ctx->req_id, -MACRDNA_LX_EIO, NULL, 0);
		free(ctx);
		return;
	}

	const uint64_t *words = (const uint64_t *)rbuf;
	uint64_t handle = words[0];

	struct rt_lx_map_info info = {0};
	int r = rt_lx_map_info(ctx->lx, handle, &info);
	if (r != 0) {
		(void)rt_lx_munmap(ctx->lx, handle);
		(void)macrdna_peer_reply_simple(ctx->peer, ctx->op, ctx->req_id, r, NULL, 0);
		free(ctx);
		return;
	}

	struct macrdna_extents ext;
	macrdna_extents_init(&ext, &g_dart_slabs);
	r = rt_lx_map_ranges(ctx->lx, handle, collect_mmap_range, &ext);
	if (r != 0 || ext.err != 0 || ext.count == 0) {
		int32_t err = ext.err ? ext.err : (r ? r : -MACRDNA_LX_EINVAL);
		macrdna_extents_destroy(&ext);
		(void)rt_lx_munmap(ctx->lx, handle);
		(void)macrdna_peer_reply_simple(ctx->peer, ctx->op, ctx->req_id, err, NULL, 0);
		free(ctx);
		return;
	}

	struct macrdna_lx_mmap_resp resp = {
		.handle   = handle,
		.length   = info.length,
		.backing  = info.backing,
		.cache    = info.cache,
		.reserved = 0,
		.nextents = ext.count,
	};
	struct macrdna_reply_spec rs = {
		.op        = ctx->op,
		.req_id    = ctx->req_id,
		.status    = 0,
		.part0     = &resp,
		.part0_len = sizeof(resp),
		.part1     = ext.items,
		.part1_len = ext.count * (uint32_t)sizeof(*ext.items),
		.slab_mask = ext.slab_mask,
	};
	int32_t sr = macrdna_peer_reply(ctx->peer, &rs);
	macrdna_extents_destroy(&ext);
	if (sr != 0) {
		(void)rt_lx_munmap(ctx->lx, handle);
		/* Safe no-op if peer closed; emits clean error if pre-send slab lookup failed */
		(void)macrdna_peer_reply_simple(ctx->peer, ctx->op, ctx->req_id, sr, NULL, 0);
	} else if (info.backing == MACRDNA_RANGE_BAR) {
		conn_mark_bar_mapped(ctx->conn);
	}
	free(ctx);
}

/* ------------------------------------------------------------------------- */
/* Telemetry helpers (250 ms cached AMDGPU_INFO under g_drm_info_lock)       */
/* ------------------------------------------------------------------------- */

static bool query_sensor_u32(uint32_t sensor_id, uint32_t *out)
{
	uint32_t val = 0;
	if (rt_drm_info_query(g_drm_info, MACRDNA_AMDGPU_INFO_SENSOR,
			      &sensor_id, sizeof(sensor_id), &val, sizeof(val)) == 0) {
		*out = val;
		return true;
	}
	return false;
}

static void sample_sensor_u32(uint32_t sensor_id, uint32_t bit,
			      uint32_t *dst, uint32_t *valid_mask)
{
	uint32_t val = 0;
	if (query_sensor_u32(sensor_id, &val)) {
		*dst = val;
		*valid_mask |= bit;
	}
}

static void close_drm_info(void)
{
	pthread_mutex_lock(&g_drm_info_lock);
	if (g_drm_info) {
		rt_drm_info_close(g_drm_info);
		g_drm_info = NULL;
	}
	pthread_mutex_unlock(&g_drm_info_lock);
}

static void fill_power_telemetry(struct macrdna_telemetry_resp *t)
{
	struct macrdna_power_telemetry ptel;
	if (!g_power)
		return;
	memset(&ptel, 0, sizeof(ptel));
	macrdnad_power_telemetry_snapshot(g_power, &ptel);
	if (ptel.power_cap_valid) {
		t->power_cap_w         = ptel.power_cap_w;
		t->power_cap_default_w = ptel.power_cap_default_w;
		t->sensor_valid_mask |= MACRDNA_SENSOR_POWER_CAP_VALID;
	}
	if (ptel.fan_valid) {
		t->fan_rpm     = ptel.fan_rpm;
		t->fan_pwm_pct = ptel.fan_pwm_pct;
		t->sensor_valid_mask |= MACRDNA_SENSOR_FAN_VALID;
	}
}

/* KFD gfx_target_version is static for the lifetime of the device; latch it on first success. */
static _Atomic uint32_t g_gfx_target_version = 0;

static uint32_t current_gfx_target_version(void)
{
	uint32_t v = atomic_load_explicit(&g_gfx_target_version, memory_order_acquire);
	if (v != 0)
		return v;
	struct macrdna_kfd_device_facts facts;
	if (macrdnad_device_snapshot_facts(&facts) != 0)
		return 0;
	v = facts.gfx_target_version;
	if (v != 0)
		atomic_store_explicit(&g_gfx_target_version, v, memory_order_release);
	return v;
}

static void handle_telemetry(struct macrdna_conn *conn, struct macrdna_peer *peer,
			     const struct macrdna_msg_hdr *hdr)
{
	struct macrdna_telemetry_resp resp;
	memset(&resp, 0, sizeof(resp));

	pthread_mutex_lock(&g_drm_info_lock);
	if (g_drm_info) {
		uint64_t cache_now_ns = monotonic_ns();
		if (!g_sensor_cache.valid ||
		    cache_now_ns < g_sensor_cache.timestamp_ns ||
		    (cache_now_ns - g_sensor_cache.timestamp_ns) >= MACRDNA_TELEMETRY_CACHE_NS) {
			struct macrdna_telemetry_resp snap;
			memset(&snap, 0, sizeof(snap));

			uint32_t uval = 0;
			if (query_sensor_u32(MACRDNA_AMDGPU_SENSOR_GPU_TEMP, &uval)) {
				memcpy(&snap.gpu_temp_mc, &uval, sizeof(snap.gpu_temp_mc));
				snap.sensor_valid_mask |= MACRDNA_SENSOR_TEMP_VALID;
			}
			sample_sensor_u32(MACRDNA_AMDGPU_SENSOR_GPU_LOAD, MACRDNA_SENSOR_LOAD_VALID,
					  &snap.gpu_load_pct, &snap.sensor_valid_mask);
			if (query_sensor_u32(MACRDNA_AMDGPU_SENSOR_GPU_AVG_POWER, &uval) ||
			    query_sensor_u32(MACRDNA_AMDGPU_SENSOR_GPU_INPUT_POWER, &uval)) {
				snap.gpu_power_w = uval;
				snap.sensor_valid_mask |= MACRDNA_SENSOR_POWER_VALID;
			}
			sample_sensor_u32(MACRDNA_AMDGPU_SENSOR_GFX_SCLK, MACRDNA_SENSOR_SCLK_VALID,
					  &snap.gfx_sclk_mhz, &snap.sensor_valid_mask);
			sample_sensor_u32(MACRDNA_AMDGPU_SENSOR_GFX_MCLK, MACRDNA_SENSOR_MCLK_VALID,
					  &snap.gfx_mclk_mhz, &snap.sensor_valid_mask);
			sample_sensor_u32(MACRDNA_AMDGPU_SENSOR_VDDGFX, MACRDNA_SENSOR_VDDGFX_VALID,
					  &snap.vddgfx_mv, &snap.sensor_valid_mask);

			struct macrdna_amdgpu_memory_info mem;
			memset(&mem, 0, sizeof(mem));
			if (rt_drm_info_query(g_drm_info, MACRDNA_AMDGPU_INFO_MEMORY,
					      NULL, 0, &mem, sizeof(mem)) == 0) {
				snap.vram_total_bytes     = mem.vram.total_heap_size;
				snap.vram_usable_bytes    = mem.vram.usable_heap_size;
				snap.vram_used_bytes      = mem.vram.heap_usage;
				snap.vis_vram_total_bytes = mem.cpu_accessible_vram.total_heap_size;
				snap.vis_vram_used_bytes  = mem.cpu_accessible_vram.heap_usage;
				snap.gtt_total_bytes      = mem.gtt.total_heap_size;
				snap.gtt_used_bytes       = mem.gtt.heap_usage;
				snap.sensor_valid_mask |= MACRDNA_SENSOR_MEM_VALID;
			}

			fill_power_telemetry(&snap);

			g_sensor_cache.snapshot = snap;
			g_sensor_cache.timestamp_ns = monotonic_ns();
			g_sensor_cache.valid = true;
		}
		resp = g_sensor_cache.snapshot;
	} else {
		fill_power_telemetry(&resp);
	}
	pthread_mutex_unlock(&g_drm_info_lock);

	struct macrdna_bridge_stats st;
	macrdna_bridge_get_stats(&st);
	resp.vendor_id         = st.vendor_id;
	resp.device_id         = st.device_id;
	resp.revision_id       = st.revision_id;
	resp.dart_pool_bytes   = st.dart_pool_bytes;
	resp.dart_used_bytes   = st.dart_used_bytes;
	resp.dart_peak_bytes   = st.dart_peak_bytes;
	resp.dart_alloc_count  = st.dart_alloc_count;
	resp.dart_free_count   = st.dart_free_count;
	resp.irq_handled_count = st.irq_handled_count;
	resp.gfx_target_version = current_gfx_target_version();

	uint64_t now_ns = monotonic_ns();
	resp.uptime_ms = (now_ns >= g_start_ns) ? ((now_ns - g_start_ns) / 1000000ULL) : 0;

	if (st.vendor_id == 0x1002 && st.device_id == 0x7551) {
		snprintf(resp.product_name, sizeof(resp.product_name),
			 "AMD Radeon AI PRO R9700");
	} else if (st.vendor_id == 0x1002 && st.device_id == 0x7550) {
		snprintf(resp.product_name, sizeof(resp.product_name),
			 "AMD Radeon RX 9070");
	} else {
		snprintf(resp.product_name, sizeof(resp.product_name),
			 "AMD GPU (%04x:%04x)", st.vendor_id, st.device_id);
	}
	if (macrdnad_display_is_enabled(g_display))
		resp.sensor_valid_mask |= MACRDNA_SENSOR_DISPLAY_ENABLED;

	/* Count and list active GPU clients (exclude telemetry-only connections) */
	size_t pos = 0;
	pthread_mutex_lock(&g_conns_lock);
	for (struct macrdna_conn *c = g_conns; c; c = c->next) {
		if (c == conn || atomic_load(&c->closed))
			continue;
		if (!atomic_load_explicit(&c->has_gpu_session, memory_order_acquire))
			continue;
		resp.active_clients++;
		const char *name = c->peer_comm[0] ? c->peer_comm : "client";
		if (pos + 2 < sizeof(resp.client_names)) {
			int w = snprintf(resp.client_names + pos,
					 sizeof(resp.client_names) - pos,
					 "%s%s", pos ? "," : "", name);
			if (w > 0) {
				size_t adv = (size_t)w;
				if (pos + adv >= sizeof(resp.client_names))
					pos = sizeof(resp.client_names) - 1;
				else
					pos += adv;
			}
		}
	}
	pthread_mutex_unlock(&g_conns_lock);

	(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, 0, &resp, sizeof(resp));
}

/* ------------------------------------------------------------------------- */
/* Request dispatcher                                                        */
/* ------------------------------------------------------------------------- */

static void handle_request(struct macrdna_peer *peer, const struct macrdna_msg_hdr *hdr,
			   const uint8_t *payload, void *user_ctx)
{
	struct macrdna_conn *conn = (struct macrdna_conn *)user_ctx;
	int latched = atomic_load_explicit(&conn->latched_err, memory_order_acquire);
	if (latched != 0 && is_lx_gpu_op(hdr->op)) {
		if (!(hdr->flags & MACRDNA_FLAG_NOREPLY)) {
			struct macrdna_reply_spec rs = {
				.op = hdr->op,
				.req_id = hdr->req_id,
				.flags = MACRDNA_FLAG_ERR_LATCHED,
				.status = latched,
				.part0 = NULL,
				.part0_len = 0,
				.part1 = NULL,
				.part1_len = 0,
				.slab_mask = 0,
			};
			(void)macrdna_peer_reply(peer, &rs);
		}
		return;
	}

	switch (hdr->op) {
	case MACRDNA_OP_PING:
		(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, 0, NULL, 0);
		return;

	case MACRDNA_OP_LX_IDENTITY: {
		struct macrdna_pci_identity id = {0};
		macrdna_bridge_get_identity(&id);
		struct macrdna_lx_identity_resp resp = {
			.domain       = id.domain,
			.bus          = id.bus,
			.dev          = id.dev,
			.func         = id.func,
			.revision_id  = id.revision_id,
			.vendor_id    = id.vendor_id,
			.device_id    = id.device_id,
			.subvendor_id = id.subvendor_id,
			.subdevice_id = id.subdevice_id,
			.reserved     = 0,
		};
		(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, 0, &resp, sizeof(resp));
		return;
	}

	case MACRDNA_OP_LX_OPEN: {
		if (hdr->payload_len < sizeof(struct macrdna_lx_open_req)) {
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, -MACRDNA_LX_EINVAL, NULL, 0);
			return;
		}
		int err = 0;
		struct rt_lx_client *lx = ensure_lx_client(conn, &err);
		if (!lx) {
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, err ? err : -MACRDNA_LX_ENOMEM, NULL, 0);
			return;
		}
		struct macrdna_lx_open_req req;
		memcpy(&req, payload, sizeof(req));
		struct async_op_ctx *ctx = (struct async_op_ctx *)calloc(1, sizeof(*ctx));
		if (!ctx) {
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, -MACRDNA_LX_ENOMEM, NULL, 0);
			return;
		}
		ctx->conn = conn;
		ctx->peer = peer;
		ctx->lx = lx;
		ctx->op = hdr->op;
		ctx->req_id = hdr->req_id;
		ctx->open_dev = req.dev;
		uint64_t in[MLG_LX_OP_OPEN_ARGS] = { MLG_LX_OP_OPEN, req.dev, req.linux_flags };
		uint64_t token = 0;
		int r = rt_lx_op_async(lx, in, MLG_LX_OP_OPEN_ARGS, on_lx_open_done, ctx, &token);
		if (r != 0) {
			free(ctx);
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, r, NULL, 0);
		}
		return;
	}

	case MACRDNA_OP_LX_CLOSE: {
		if (hdr->payload_len < sizeof(struct macrdna_lx_close_req)) {
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, -MACRDNA_LX_EINVAL, NULL, 0);
			return;
		}
		int err = 0;
		struct rt_lx_client *lx = ensure_lx_client(conn, &err);
		if (!lx) {
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, -MACRDNA_LX_EBADF, NULL, 0);
			return;
		}
		struct macrdna_lx_close_req req;
		memcpy(&req, payload, sizeof(req));
		struct async_op_ctx *ctx = (struct async_op_ctx *)calloc(1, sizeof(*ctx));
		if (!ctx) {
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, -MACRDNA_LX_ENOMEM, NULL, 0);
			return;
		}
		ctx->conn = conn;
		ctx->peer = peer;
		ctx->lx = lx;
		ctx->op = hdr->op;
		ctx->req_id = hdr->req_id;
		ctx->close_fd = req.fd;
		uint64_t in[MLG_LX_OP_CLOSE_ARGS] = {
			MLG_LX_OP_CLOSE, (uint64_t)(int64_t)req.fd
		};
		uint64_t token = 0;
		int r = rt_lx_op_async(lx, in, MLG_LX_OP_CLOSE_ARGS, on_lx_close_done, ctx, &token);
		if (r != 0) {
			free(ctx);
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, r, NULL, 0);
		}
		return;
	}

	case MACRDNA_OP_LX_IOCTL: {
		bool want_noreply = (hdr->flags & MACRDNA_FLAG_NOREPLY) != 0;
		if (hdr->payload_len < sizeof(struct macrdna_lx_ioctl_req)) {
			if (!want_noreply)
				(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id,
				                                -MACRDNA_LX_EINVAL, NULL, 0);
			else
				latch_conn_err(conn, -MACRDNA_LX_EINVAL);
			return;
		}
		int err = 0;
		struct rt_lx_client *lx = ensure_lx_client(conn, &err);
		if (!lx) {
			int lerr = err ? err : -MACRDNA_LX_EBADF;
			if (!want_noreply)
				(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, lerr,
				                                NULL, 0);
			else
				latch_conn_err(conn, lerr);
			return;
		}
		struct macrdna_lx_ioctl_req req;
		memcpy(&req, payload, sizeof(req));
		const void *frame = payload + sizeof(req);
		size_t frame_bytes = hdr->payload_len - sizeof(req);
		atomic_fetch_add_explicit(&conn->ioctl_count, 1, memory_order_relaxed);
		if (req.cmd == MACRDNA_DRM_IOCTL_AMDGPU_CS)
			atomic_fetch_add_explicit(&conn->cs_count, 1, memory_order_relaxed);

		if (want_noreply) {
			/*
			 * Execute NOREPLY ioctls (CS pipelining) strictly in FIFO order
			 * inline on conn_thread_main via blocking rt_lx_ioctl() — never
			 * rt_lx_ioctl_async(), which reorders and shares arg pages.
			 */
			uint64_t out_bytes = 0;
			int chk = mlg_lx_frame_check(frame, frame_bytes, req.cmd, &out_bytes);
			if (chk != 0) {
				latch_conn_err(conn, chk);
				return;
			}
			uint64_t rcap = mlg_lx_reply_bytes(out_bytes);
			if (rcap > MACRDNA_MAX_PAYLOAD_BYTES) {
				latch_conn_err(conn, -MACRDNA_LX_E2BIG);
				return;
			}
			uint8_t rlocal[256];
			uint8_t *rbuf =
				(rcap <= sizeof(rlocal)) ? rlocal : (uint8_t *)malloc((size_t)rcap);
			if (!rbuf) {
				latch_conn_err(conn, -MACRDNA_LX_ENOMEM);
				return;
			}

			struct macrdna_fault_gem_va_info va_info;
			struct macrdna_fault_cs_info cs_info;
			bool has_va_info =
				macrdna_fault_decode_gem_va(req.cmd, frame, frame_bytes, &va_info);
			bool has_cs_info =
				macrdna_fault_decode_cs(req.cmd, frame, frame_bytes, &cs_info);

			uint64_t deadline_ns = monotonic_ns() + 50ULL * 1000000ULL;
			uint64_t backoff_us = 250ULL;
			int r = 0;
			int64_t result = 0;
			size_t last_reply_bytes = 0;
			for (;;) {
				size_t reply_bytes = 0;
				result = 0;
				r = rt_lx_ioctl(lx, req.fd, req.cmd, frame, frame_bytes, rbuf,
				                (size_t)rcap, &reply_bytes, &result);
				last_reply_bytes = reply_bytes;
				if (r != -MACRDNA_LX_ENOMEM &&
				    !(r == 0 && result == -MACRDNA_LX_ENOMEM))
					break;
				if (atomic_load_explicit(&conn->closed, memory_order_acquire) ||
				    atomic_load_explicit(&g_stopping, memory_order_acquire))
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

			if (r == 0 && result == 0) {
				record_ioctl_fault_events(conn, req.fd, &va_info, has_va_info,
				                          &cs_info, has_cs_info, rbuf,
				                          last_reply_bytes);
			}

			if (rbuf != rlocal)
				free(rbuf);
			if (r != 0 || result < 0) {
				int err_val = (r != 0) ? r : (int)result;
				latch_conn_err(conn, err_val);
			}
			return;
		}

		bool want_async = (hdr->flags & MACRDNA_FLAG_ASYNC) != 0;
		if (!want_async) {
			uint64_t out_bytes = 0;
			int chk = mlg_lx_frame_check(frame, frame_bytes, req.cmd, &out_bytes);
			if (chk != 0) {
				(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, chk, NULL, 0);
				return;
			}
			uint64_t rcap = mlg_lx_reply_bytes(out_bytes);
			if (rcap >
			    MACRDNA_MAX_PAYLOAD_BYTES - sizeof(struct macrdna_lx_ioctl_resp)) {
				(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id,
				                                -MACRDNA_LX_E2BIG, NULL, 0);
				return;
			}
			uint8_t rlocal[4096];
			uint8_t *rbuf = NULL;
			if (rcap > 0) {
				rbuf = (rcap <= sizeof(rlocal)) ? rlocal
				                                : (uint8_t *)malloc((size_t)rcap);
				if (!rbuf) {
					(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id,
					                                -MACRDNA_LX_ENOMEM, NULL,
					                                0);
					return;
				}
			}
			size_t reply_bytes = 0;
			int64_t result = 0;
			int r = rt_lx_ioctl_nosleep(lx, req.fd, req.cmd, frame, frame_bytes,
						    rbuf, (size_t)rcap, &reply_bytes, &result);
			if (r == 0) {
				if (reply_bytes > MACRDNA_MAX_PAYLOAD_BYTES - sizeof(struct macrdna_lx_ioctl_resp)) {
					if (rbuf && rbuf != rlocal)
						free(rbuf);
					(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id,
								       -MACRDNA_LX_E2BIG, NULL, 0);
					return;
				}
				if (result == 0) {
					struct macrdna_fault_gem_va_info va_info;
					struct macrdna_fault_cs_info cs_info;
					bool has_va_info = macrdna_fault_decode_gem_va(
						req.cmd, frame, frame_bytes, &va_info);
					bool has_cs_info = macrdna_fault_decode_cs(
						req.cmd, frame, frame_bytes, &cs_info);
					record_ioctl_fault_events(conn, req.fd, &va_info,
					                          has_va_info, &cs_info,
					                          has_cs_info, rbuf, reply_bytes);
				}
				if (result == 0 && req.cmd == MACRDNA_DRM_IOCTL_AMDGPU_INFO &&
				    rbuf && reply_bytes > 0) {
					struct macrdna_bridge_stats bst;
					macrdna_bridge_get_stats(&bst);
					(void)macrdnad_gaming_clamp_ioctl_reply(
						req.cmd, frame, frame_bytes, rbuf, reply_bytes,
						g_dart_ceiling_bytes, bst.dart_used_bytes);
				}
				struct macrdna_lx_ioctl_resp resp = { .result = result };
				struct macrdna_reply_spec rs = {
					.op        = hdr->op,
					.req_id    = hdr->req_id,
					.status    = 0,
					.part0     = &resp,
					.part0_len = sizeof(resp),
					.part1     = reply_bytes > 0 ? rbuf : NULL,
					.part1_len = (uint32_t)reply_bytes,
				};
				int32_t sr = macrdna_peer_reply(peer, &rs);
				if (rbuf && rbuf != rlocal)
					free(rbuf);
				if (sr != 0)
					(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, sr, NULL, 0);
				return;
			}
			if (rbuf && rbuf != rlocal)
				free(rbuf);
			if (r != -MACRDNA_LX_EDEADLK) {
				(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, r, NULL, 0);
				return;
			}
			/* Fall through to async worker if call may sleep */
		}

		struct async_op_ctx *ctx = (struct async_op_ctx *)calloc(1, sizeof(*ctx));
		if (!ctx) {
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, -MACRDNA_LX_ENOMEM, NULL, 0);
			return;
		}
		ctx->conn = conn;
		ctx->peer = peer;
		ctx->lx = lx;
		ctx->op = hdr->op;
		ctx->req_id = hdr->req_id;
		ctx->ioctl_fd = req.fd;
		(void)macrdnad_gaming_find_info_target(req.cmd, frame, frame_bytes,
		                                       &ctx->gaming_info);
		ctx->has_va_info =
			macrdna_fault_decode_gem_va(req.cmd, frame, frame_bytes, &ctx->va_info);
		ctx->has_cs_info =
			macrdna_fault_decode_cs(req.cmd, frame, frame_bytes, &ctx->cs_info);
		uint64_t token = 0;
		int r = rt_lx_ioctl_async(lx, req.fd, req.cmd, frame, frame_bytes,
					  on_lx_ioctl_done, ctx, &token);
		if (r != 0) {
			free(ctx);
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, r, NULL, 0);
		}
		return;
	}

	case MACRDNA_OP_LX_MMAP: {
		if (hdr->payload_len < sizeof(struct macrdna_lx_mmap_req)) {
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, -MACRDNA_LX_EINVAL, NULL, 0);
			return;
		}
		int err = 0;
		struct rt_lx_client *lx = ensure_lx_client(conn, &err);
		if (!lx) {
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, err ? err : -MACRDNA_LX_EBADF, NULL, 0);
			return;
		}
		struct macrdna_lx_mmap_req req;
		memcpy(&req, payload, sizeof(req));
		struct async_op_ctx *ctx = (struct async_op_ctx *)calloc(1, sizeof(*ctx));
		if (!ctx) {
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, -MACRDNA_LX_ENOMEM, NULL, 0);
			return;
		}
		ctx->conn = conn;
		ctx->peer = peer;
		ctx->lx = lx;
		ctx->op = hdr->op;
		ctx->req_id = hdr->req_id;
		ctx->mmap_offset = req.offset;
		ctx->mmap_length = req.length;
		uint64_t in[MLG_LX_OP_MMAP_ARGS] = {
			MLG_LX_OP_MMAP, (uint64_t)(int64_t)req.fd,
			req.offset, req.length, req.prot, req.flags
		};
		uint64_t token = 0;
		int r = rt_lx_op_async(lx, in, MLG_LX_OP_MMAP_ARGS, on_lx_mmap_done, ctx, &token);
		if (r != 0) {
			free(ctx);
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, r, NULL, 0);
		}
		return;
	}

	case MACRDNA_OP_LX_MMAP_COMMIT: {
		if (hdr->payload_len < sizeof(struct macrdna_lx_mmap_commit_req)) {
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, -MACRDNA_LX_EINVAL, NULL, 0);
			return;
		}
		int err = 0;
		struct rt_lx_client *lx = ensure_lx_client(conn, &err);
		if (!lx) {
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, -MACRDNA_LX_EBADF, NULL, 0);
			return;
		}
		struct macrdna_lx_mmap_commit_req req;
		memcpy(&req, payload, sizeof(req));
		if (req.handle == MACRDNA_SYNTH_HDP_HANDLE) {
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, 0, NULL, 0);
			return;
		}
		int r = rt_lx_mmap_commit(lx, req.handle, req.client_va);
		(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, r, NULL, 0);
		return;
	}

	case MACRDNA_OP_LX_MUNMAP: {
		if (hdr->payload_len < sizeof(struct macrdna_lx_munmap_req)) {
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, -MACRDNA_LX_EINVAL, NULL, 0);
			return;
		}
		int err = 0;
		struct rt_lx_client *lx = ensure_lx_client(conn, &err);
		if (!lx) {
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, -MACRDNA_LX_EBADF, NULL, 0);
			return;
		}
		struct macrdna_lx_munmap_req req;
		memcpy(&req, payload, sizeof(req));
		if (req.handle == MACRDNA_SYNTH_HDP_HANDLE) {
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, 0, NULL, 0);
			return;
		}
		struct async_op_ctx *ctx = (struct async_op_ctx *)calloc(1, sizeof(*ctx));
		if (!ctx) {
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, -MACRDNA_LX_ENOMEM, NULL, 0);
			return;
		}
		ctx->peer = peer;
		ctx->lx = lx;
		ctx->op = hdr->op;
		ctx->req_id = hdr->req_id;
		uint64_t in[MLG_LX_OP_MUNMAP_ARGS] = { MLG_LX_OP_MUNMAP, req.handle };
		uint64_t token = 0;
		int r = rt_lx_op_async(lx, in, MLG_LX_OP_MUNMAP_ARGS, on_lx_simple_done, ctx, &token);
		if (r != 0) {
			free(ctx);
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, r, NULL, 0);
		}
		return;
	}

	case MACRDNA_OP_LX_BAR_RW: {
		if (hdr->payload_len < sizeof(struct macrdna_lx_bar_rw_req)) {
			if (!(hdr->flags & MACRDNA_FLAG_NOREPLY))
				(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, -MACRDNA_LX_EINVAL, NULL, 0);
			return;
		}
		struct macrdna_lx_bar_rw_req req;
		memcpy(&req, payload, sizeof(req));
		uint64_t val = req.value;
		int r = macrdna_bridge_bar_rw(req.bar, req.offset, req.width,
					     req.is_write != 0, &val);
		if (r != 0) {
			if (!(hdr->flags & MACRDNA_FLAG_NOREPLY))
				(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, -MACRDNA_LX_EIO, NULL, 0);
			return;
		}
		if (!(hdr->flags & MACRDNA_FLAG_NOREPLY)) {
			struct macrdna_lx_bar_rw_resp resp = { .value = val };
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, 0, &resp, sizeof(resp));
		}
		return;
	}

	case MACRDNA_OP_LX_KFD_TOPOLOGY: {
		struct macrdna_kfd_device_facts facts;
		int r = macrdnad_device_snapshot_facts(&facts);
		uint8_t *blob = NULL;
		size_t blen = 0;
		if (r == 0)
			r = macrdna_kfd_sysfs_encode(&facts, &blob, &blen);
		if (r != 0 || !blob) {
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, r ? r : -MACRDNA_LX_ENODEV, NULL, 0);
			return;
		}
		(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, 0, blob, (uint32_t)blen);
		free(blob);
		return;
	}

	case MACRDNA_OP_TELEMETRY:
		handle_telemetry(conn, peer, hdr);
		return;

	case MACRDNA_OP_POWER_GET: {
		struct macrdna_power_state_resp resp;
		if (!g_power) {
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id,
						       -MACRDNA_LX_ENODEV, NULL, 0);
			return;
		}
		memset(&resp, 0, sizeof(resp));
		int32_t r = macrdnad_power_get(g_power, &resp);
		(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, r,
					       r == 0 ? &resp : NULL, r == 0 ? (uint32_t)sizeof(resp) : 0);
		return;
	}

	case MACRDNA_OP_POWER_SET: {
		struct macrdna_power_set_req req;
		struct macrdna_power_state_resp resp;
		if (hdr->payload_len != sizeof(req)) {
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id,
						       -MACRDNA_LX_EINVAL, NULL, 0);
			return;
		}
		if (!g_power) {
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id,
						       -MACRDNA_LX_ENODEV, NULL, 0);
			return;
		}
		memcpy(&req, payload, sizeof(req));
		memset(&resp, 0, sizeof(resp));
		int32_t r = macrdnad_power_apply(g_power, &req, &resp);
		if (r == 0) {
			pthread_mutex_lock(&g_drm_info_lock);
			g_sensor_cache.valid = false;
			pthread_mutex_unlock(&g_drm_info_lock);
		}
		(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, r,
					       r == 0 ? &resp : NULL, r == 0 ? (uint32_t)sizeof(resp) : 0);
		return;
	}

	case MACRDNA_OP_LX_SCANOUT: {
		/*
		 * Refuse a disabled display or a malformed request before it creates
		 * the connection's rt_lx_client.
		 */
		if (!macrdnad_display_is_enabled(g_display)) {
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id,
			                                -MACRDNA_LX_ENODEV, NULL, 0);
			return;
		}
		if (!payload || hdr->payload_len != sizeof(struct macrdna_lx_scanout_req)) {
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id,
			                                -MACRDNA_LX_EINVAL, NULL, 0);
			return;
		}
		int err = 0;
		struct rt_lx_client *lx = ensure_lx_client(conn, &err);
		if (!lx) {
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id,
			                                err ? err : -MACRDNA_LX_EBADF, NULL, 0);
			return;
		}
		macrdnad_display_handle_scanout(g_display, peer, lx, hdr->req_id, payload,
		                                hdr->payload_len);
		return;
	}

	case MACRDNA_OP_DISPLAY_CTRL:
		macrdnad_display_handle_ctrl(g_display, peer, hdr->req_id, payload,
		                             hdr->payload_len);
		return;

	case MACRDNA_OP_DISPLAY_SURFACE_ALLOC:
		macrdnad_display_handle_surface_alloc(g_display, &g_dart_slabs, peer, conn,
		                                      hdr->req_id, payload, hdr->payload_len);
		return;

	case MACRDNA_OP_DISPLAY_SURFACE_FREE:
		macrdnad_display_handle_surface_free(g_display, peer, conn, hdr->req_id, payload,
		                                     hdr->payload_len);
		return;

	case MACRDNA_OP_DISPLAY_PRESENT:
		macrdnad_display_handle_present(g_display, peer, conn, hdr->req_id, payload,
		                                hdr->payload_len);
		return;

	default:
		if (hdr->op >= MACRDNA_OP_HSA_INFO && hdr->op < MACRDNA_OP_IMPORT_IOSURF) {
			macrdnad_hsa_handle(peer, &g_dart_slabs, &conn->hsa, (int)conn->peer_pid,
					   conn->peer_comm, hdr, payload);
			if (conn->hsa != NULL) {
				atomic_store_explicit(&conn->has_gpu_session, true,
						      memory_order_release);
				if (hdr->op == MACRDNA_OP_HSA_BAR_ENABLE ||
				    hdr->op == MACRDNA_OP_HSA_BO_MAP_CPU)
					conn_mark_bar_mapped(conn);
			}
			return;
		}
		if (!(hdr->flags & MACRDNA_FLAG_NOREPLY))
			(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, -MACRDNA_LX_ENOTTY, NULL, 0);
		return;
	}
}

/* ------------------------------------------------------------------------- */
/* Connection thread (scoped via macrdna_peer_serve two-phase teardown)       */
/* ------------------------------------------------------------------------- */

static void on_peer_open(struct macrdna_peer *peer, void *user_ctx)
{
	struct macrdna_conn *conn = (struct macrdna_conn *)user_ctx;
	pthread_mutex_lock(&g_conns_lock);
	conn->peer = peer;
	if (atomic_load(&g_stopping) || atomic_load(&conn->closed))
		macrdna_peer_shutdown(peer);
	pthread_mutex_unlock(&g_conns_lock);
}

static void on_peer_disconnect(struct macrdna_peer *peer, int32_t reason, void *user_ctx)
{
	(void)peer;
	struct macrdna_conn *conn = (struct macrdna_conn *)user_ctx;
	if (reason == -MACRDNA_LX_EPROTO) {
		fprintf(stderr, "[macrdnad] client pid=%d (%s) wire protocol error\n",
			(int)conn->peer_pid, conn->peer_comm);
	}

	pthread_mutex_lock(&g_conns_lock);
	conn->peer = NULL;
	atomic_store(&conn->closed, true);
	atomic_store_explicit(&conn->has_gpu_session, false, memory_order_release);
	pthread_mutex_unlock(&g_conns_lock);

	/*
	 * Destroy rt_lx_client and macrdnad_hsa synchronously while macrdna_peer_serve
	 * holds the peer alive (marked closed + SHUT_RDWR): joins all async workers
	 * before macrdna_peer_serve closes the fd and destroys write_lock.
	 */
	pthread_mutex_lock(&conn->lx_lock);
	struct rt_lx_client *lx = conn->lx;
	conn->lx = NULL;
	pthread_mutex_unlock(&conn->lx_lock);

	bool had_gpu = (lx != NULL || conn->hsa != NULL);

	macrdnad_display_cleanup_owner(g_display, conn);

	if (lx) {
		fprintf(stderr, "[macrdnad] client pid=%d (%s) disconnected; tearing down rt_lx_client\n",
			(int)conn->peer_pid, conn->peer_comm);
		macrdnad_display_drain_client(g_display, lx);
		rt_lx_client_destroy(lx);
	}
	if (conn->hsa) {
		fprintf(stderr, "[macrdnad] client pid=%d (%s) disconnected; tearing down KFD session\n",
			(int)conn->peer_pid, conn->peer_comm);
		macrdnad_hsa_destroy(conn->hsa);
		conn->hsa = NULL;
	}
	if (atomic_exchange_explicit(&conn->has_bar_map, false, memory_order_acq_rel))
		macrdna_recovery_gate_bar_client_release();

	uint64_t ioctls = (uint64_t)atomic_load_explicit(&conn->ioctl_count, memory_order_relaxed);
	uint64_t cs = (uint64_t)atomic_load_explicit(&conn->cs_count, memory_order_relaxed);
	if (had_gpu || ioctls > 0 || cs > 0) {
		uint64_t now_ns = monotonic_ns();
		uint64_t age_ms = (now_ns >= conn->connected_ns)
		                          ? ((now_ns - conn->connected_ns) / 1000000ULL)
		                          : 0;
		fprintf(stderr,
		        "[macrdnad] client pid=%d (%s) disconnect summary: age_ms=%llu ioctls=%llu "
		        "cs=%llu\n",
		        (int)conn->peer_pid, conn->peer_comm, (unsigned long long)age_ms,
		        (unsigned long long)ioctls, (unsigned long long)cs);
	}
}

static void *conn_thread_main(void *arg)
{
#ifdef __APPLE__
	(void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
	struct macrdna_conn *conn = (struct macrdna_conn *)arg;
	static const struct macrdna_peer_callbacks cb = {
		.on_open       = on_peer_open,
		.on_request    = handle_request,
		.on_disconnect = on_peer_disconnect,
	};

	(void)macrdna_peer_serve(conn->initial_fd, &g_dart_slabs, &cb, conn);

	pthread_mutex_lock(&g_conns_lock);
	for (struct macrdna_conn **link = &g_conns; *link; link = &(*link)->next) {
		if (*link == conn) {
			*link = conn->next;
			break;
		}
	}
	g_conn_count--;
	if (g_conn_count == 0)
		pthread_cond_broadcast(&g_conns_cv);
	pthread_mutex_unlock(&g_conns_lock);

	fd_journal_free_list(conn->fd_journals);
	conn->fd_journals = NULL;
	pthread_mutex_destroy(&conn->lx_lock);
	free(conn);
	return NULL;
}

/* ------------------------------------------------------------------------- */
/* Socket setup & daemon main                                                */
/* ------------------------------------------------------------------------- */

static int open_signal_pipe(int fds[2])
{
	if (pipe(fds) != 0) {
		perror("[macrdnad] pipe");
		return -1;
	}
	for (int i = 0; i < 2; i++) {
		(void)fcntl(fds[i], F_SETFD, FD_CLOEXEC);
		int fl = fcntl(fds[i], F_GETFL, 0);
		if (fl >= 0)
			(void)fcntl(fds[i], F_SETFL, fl | O_NONBLOCK);
	}
	return 0;
}

static void close_signal_pipe(int fds[2])
{
	for (int i = 0; i < 2; i++) {
		int fd = fds[i];
		fds[i] = -1;
		if (fd >= 0)
			close(fd);
	}
}

static void drain_pipe(int fd)
{
	if (fd < 0)
		return;
	char buf[64];
	while (read(fd, buf, sizeof(buf)) > 0) {}
}

static void dump_daemon_diagnostics(void)
{
	struct macrdna_bridge_stats st;
	uint64_t trap_reads = 0;
	uint64_t trap_writes = 0;

	macrdna_bridge_get_stats(&st);
	macrdna_bridge_get_bar0_traps(&trap_reads, &trap_writes);

	uint64_t now_ns = monotonic_ns();
	uint64_t uptime_ms = (now_ns >= g_start_ns) ? ((now_ns - g_start_ns) / 1000000ULL) : 0;

	uint64_t vm_faults =
		(uint64_t)atomic_load_explicit(&g_vm_fault_count, memory_order_relaxed);
	fprintf(stderr,
	        "[macrdnad] diagnostics: version=%s build=%s uptime_ms=%llu\n"
	        "[macrdnad]   dart: used=%llu KiB ceiling=%llu KiB pool=%llu KiB peak=%llu KiB "
	        "allocs=%llu frees=%llu\n"
	        "[macrdnad]   bar0_traps: reads=%llu writes=%llu irq_ticks=%llu irq_handled=%llu "
	        "vm_faults=%llu\n",
	        MACRDNA_VERSION, MACRDNA_BUILD_ID, (unsigned long long)uptime_ms,
	        (unsigned long long)(st.dart_used_bytes >> 10),
	        (unsigned long long)(g_dart_ceiling_bytes >> 10),
	        (unsigned long long)(st.dart_pool_bytes >> 10),
	        (unsigned long long)(st.dart_peak_bytes >> 10),
	        (unsigned long long)st.dart_alloc_count, (unsigned long long)st.dart_free_count,
	        (unsigned long long)trap_reads, (unsigned long long)trap_writes,
	        (unsigned long long)st.irq_poll_ticks, (unsigned long long)st.irq_handled_count,
	        (unsigned long long)vm_faults);

	pthread_mutex_lock(&g_conns_lock);
	unsigned int active = 0;
	for (struct macrdna_conn *c = g_conns; c; c = c->next) {
		if (!atomic_load(&c->closed))
			active++;
	}
	fprintf(stderr, "[macrdnad]   clients: total=%u active=%u\n", g_conn_count, active);
	for (struct macrdna_conn *c = g_conns; c; c = c->next) {
		if (atomic_load(&c->closed))
			continue;
		uint64_t age_ms =
			(now_ns >= c->connected_ns) ? ((now_ns - c->connected_ns) / 1000000ULL) : 0;
		uint64_t ioctls =
			(uint64_t)atomic_load_explicit(&c->ioctl_count, memory_order_relaxed);
		uint64_t cs = (uint64_t)atomic_load_explicit(&c->cs_count, memory_order_relaxed);
		bool gpu = atomic_load_explicit(&c->has_gpu_session, memory_order_acquire);
		char pasids_buf[64];
		size_t ppos = 0u;
		pasids_buf[0] = '\0';
		for (struct macrdna_fd_journal *e = c->fd_journals; e; e = e->next) {
			if (e->pasid == 0u)
				continue;
			int w = snprintf(pasids_buf + ppos, sizeof(pasids_buf) - ppos, "%s%u",
			                 ppos ? "," : "", e->pasid);
			if (w <= 0)
				break;
			ppos += (size_t)w;
			if (ppos >= sizeof(pasids_buf)) {
				ppos = sizeof(pasids_buf) - 1u;
				break;
			}
		}
		if (!pasids_buf[0])
			snprintf(pasids_buf, sizeof(pasids_buf), "none");
		fprintf(stderr,
		        "[macrdnad]   client pid=%d (%s) gpu=%d pasids=%s ioctls=%llu cs=%llu "
		        "age_ms=%llu\n",
		        (int)c->peer_pid, c->peer_comm, gpu ? 1 : 0, pasids_buf,
		        (unsigned long long)ioctls, (unsigned long long)cs,
		        (unsigned long long)age_ms);
	}
	pthread_mutex_unlock(&g_conns_lock);

	char timing_buf[8192];
	long tlen = rt_lx_timing_show(timing_buf, sizeof(timing_buf));
	if (tlen > 0) {
		if ((unsigned long)tlen >= sizeof(timing_buf))
			tlen = (long)(sizeof(timing_buf) - 1);
		timing_buf[tlen] = '\0';
		fprintf(stderr, "[macrdnad]   lx_timing:\n%s", timing_buf);
		if (timing_buf[tlen - 1] != '\n')
			fputc('\n', stderr);
	}
	fflush(stderr);
}

/*
 * Make sure `path` is a directory this user owns that is not a symlink and not writable by anyone
 * else, creating it 0700 when missing.
 */
static int ensure_private_dir(const char *path)
{
	if (mkdir(path, 0700) != 0 && errno != EEXIST) {
		fprintf(stderr, "[macrdnad] cannot create %s: %s\n", path, strerror(errno));
		return -1;
	}
	struct stat st;
	if (lstat(path, &st) != 0) {
		fprintf(stderr, "[macrdnad] cannot stat %s: %s\n", path, strerror(errno));
		return -1;
	}
	if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0022) != 0) {
		fprintf(stderr,
			"[macrdnad] Refusing %s: it must be a real directory owned by uid %u and not "
			"writable by others (set %s to use a different lockfile)\n",
			path, (unsigned)geteuid(), MACRDNA_LOCK_PATH_ENV);
		return -1;
	}
	return 0;
}

/*
 * Resolve the single-GPU lockfile. It is independent of --socket: the lock guards the hardware
 * reset that happens before the listen socket exists. Order: $MACRDNA_LOCK_PATH, then
 * $HOME/.cache/macrdna/macrdnad.lock, then /tmp/macrdnad-<uid>.lock.
 */
static int resolve_lock_path(char *out, size_t cap)
{
	const char *env = getenv(MACRDNA_LOCK_PATH_ENV);
	if (env && env[0] != '\0') {
		int n = snprintf(out, cap, "%s", env);
		return (n > 0 && (size_t)n < cap) ? 0 : -1;
	}

	const char *home = getenv("HOME");
	if (home && home[0] != '\0') {
		char dir[PATH_MAX];
		int n = snprintf(dir, sizeof(dir), "%s/.cache", home);
		if (n <= 0 || (size_t)n >= sizeof(dir) || ensure_private_dir(dir) != 0)
			return -1;
		n = snprintf(dir, sizeof(dir), "%s/.cache/macrdna", home);
		if (n <= 0 || (size_t)n >= sizeof(dir) || ensure_private_dir(dir) != 0)
			return -1;
		n = snprintf(out, cap, "%s/macrdnad.lock", dir);
		return (n > 0 && (size_t)n < cap) ? 0 : -1;
	}

	int n = snprintf(out, cap, MACRDNA_LOCK_FALLBACK_FMT, (unsigned)geteuid());
	return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

static int acquire_instance_lock(void)
{
	if (resolve_lock_path(g_lock_path, sizeof(g_lock_path)) != 0) {
		fprintf(stderr, "[macrdnad] cannot resolve a lockfile path (set %s to a file you own)\n",
			MACRDNA_LOCK_PATH_ENV);
		return -1;
	}
	g_lock_fd = open(g_lock_path, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (g_lock_fd < 0) {
		fprintf(stderr, "[macrdnad] cannot open lockfile %s: %s (set %s to a writable path)\n",
			g_lock_path, strerror(errno), MACRDNA_LOCK_PATH_ENV);
		return -1;
	}
	struct stat st;
	if (fstat(g_lock_fd, &st) != 0) {
		fprintf(stderr, "[macrdnad] cannot stat lockfile %s: %s\n", g_lock_path, strerror(errno));
		close(g_lock_fd);
		g_lock_fd = -1;
		return -1;
	}
	if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1) {
		fprintf(stderr,
			"[macrdnad] Refusing unsafe lockfile %s (mode=0%o uid=%u nlink=%u): it must be a "
			"regular file owned by uid %u with a single link. Remove it or set %s to a path "
			"you own.\n",
			g_lock_path, (unsigned)st.st_mode, (unsigned)st.st_uid, (unsigned)st.st_nlink,
			(unsigned)geteuid(), MACRDNA_LOCK_PATH_ENV);
		close(g_lock_fd);
		g_lock_fd = -1;
		return -1;
	}
	if (flock(g_lock_fd, LOCK_EX | LOCK_NB) != 0) {
		fprintf(stderr, "[macrdnad] Another macrdnad instance holds %s\n", g_lock_path);
		close(g_lock_fd);
		g_lock_fd = -1;
		return -1;
	}
	(void)fchmod(g_lock_fd, 0600);
	(void)ftruncate(g_lock_fd, 0);
	char pidbuf[32];
	int pn = snprintf(pidbuf, sizeof(pidbuf), "%d\n", (int)getpid());
	if (pn > 0) {
		ssize_t wr = write(g_lock_fd, pidbuf, (size_t)pn);
		(void)wr;
	}
	return 0;
}

static void release_instance_lock(void)
{
	if (g_lock_fd >= 0) {
		close(g_lock_fd);
		g_lock_fd = -1;
	}
}

static int open_listen_socket(void)
{
	int fd = macrdna_wire_listen_unix(g_sock_path, 32);
	if (fd < 0) {
		fprintf(stderr, "[macrdnad] failed to listen on %s: %s\n",
			g_sock_path, strerror(errno));
		return -1;
	}
	g_listen_fd = fd;
	return 0;
}

static void usage(const char *argv0)
{
	fprintf(stderr,
	        "Usage: %s [options]\n"
	        "  --socket PATH        Unix socket path\n"
	        "  --reset | --no-reset reset GPU on open (default: reset)\n"
	        "  --slabs N            initial DART slabs\n"
	        "  --max-slabs M        maximum DART slabs\n"
	        "  --slab-mib S         slab size in MiB\n"
	        "  --gaming             preset for Vulkan/DXVK gaming (--slabs 4 --max-slabs 12 "
	        "--slab-mib 128 = 1536 MiB)\n"
	        "  --irq-poll-us U      IRQ poll interval in microseconds\n"
	        "  --firmware-dir PATH  external amdgpu firmware directory (default: "
	        "$MACRDNA_FW_DIR or prefix)\n"
	        "  --power-limit W      boot-time power cap override, 1..2000 W (not persisted)\n"
	        "  --power-config PATH  power.json path (default: $MACRDNA_POWER_CONFIG, XDG/HOME "
	        "config)\n"
	        "  --no-power-config    do not load or save power.json\n"
	        "  --no-overdrive       do not enable SMU OverDrive (disables fan/acoustic "
	        "tuning)\n"
	        "  --display            enable amdgpu Display Core (DCN) and LX_SCANOUT (or "
	        "$MACRDNA_DISPLAY=1)\n"
	        "  --no-display         disable Display Core (default)\n"
	        "  --display-surface-mib M  max DART memory reserved for display surfaces "
	        "(default: 256 MiB)\n"
	        "  --device SEL         GPU selector: auto | index:N | pci:1002:XXXX (default: "
	        "$MACRDNA_DEVICE or auto)\n"
	        "  --version            print version and build ID, then exit\n"
	        "  -h, --help           show this help\n",
	        argv0);
}

int main(int argc, char **argv)
{
	struct macrdna_gpu_host_config hcfg;
	macrdna_gpu_host_config_init(&hcfg);
	hcfg.tag                    = "macrdnad";
	hcfg.bridge.slab_count      = 8;
	hcfg.bridge.max_slab_count  = 16;
	hcfg.bridge.slab_size_bytes = 64ULL << 20;
	hcfg.bridge.reset_on_open   = true;
	hcfg.bridge.irq_poll_us     = 50;
	hcfg.enable_overdrive       = true;

	uint64_t display_surface_budget = MACRDNA_DISPLAY_DEFAULT_SURFACE_BUDGET_BYTES;
	uint32_t cli_power_limit_w = 0;
	bool     use_power_config  = true;
	const char *power_config_arg = NULL;

	struct macrdna_gpu_host *host = NULL;

	const char *env_sock = getenv("MACRDNA_SOCKET");
	if (env_sock && env_sock[0])
		snprintf(g_sock_path, sizeof(g_sock_path), "%s", env_sock);
	const char *env_disp = getenv("MACRDNA_DISPLAY");
	if (env_disp && (strcmp(env_disp, "1") == 0 || strcmp(env_disp, "true") == 0))
		hcfg.enable_display = true;
	const char *env_irq = getenv("MACRDNA_IRQ_POLL_US");
	if (env_irq && env_irq[0] != '\0') {
		char *end = NULL;
		errno = 0;
		unsigned long v = 0;
		if (env_irq[0] >= '0' && env_irq[0] <= '9')
			v = strtoul(env_irq, &end, 10);
		if (errno == 0 && end && end != env_irq && *end == '\0' && v >= 1ul &&
		    v <= 5000ul) {
			hcfg.bridge.irq_poll_us = (unsigned int)v;
		} else {
			fprintf(stderr,
			        "[macrdnad] Warning: ignoring invalid MACRDNA_IRQ_POLL_US='%s' "
			        "(expected 1..5000)\n",
			        env_irq);
		}
	}

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
			snprintf(g_sock_path, sizeof(g_sock_path), "%s", argv[++i]);
		} else if (strcmp(argv[i], "--reset") == 0) {
			hcfg.bridge.reset_on_open = true;
		} else if (strcmp(argv[i], "--no-reset") == 0) {
			hcfg.bridge.reset_on_open = false;
		} else if (strcmp(argv[i], "--slabs") == 0 && i + 1 < argc) {
			hcfg.bridge.slab_count = (size_t)strtoull(argv[++i], NULL, 0);
		} else if (strcmp(argv[i], "--max-slabs") == 0 && i + 1 < argc) {
			hcfg.bridge.max_slab_count = (size_t)strtoull(argv[++i], NULL, 0);
		} else if (strcmp(argv[i], "--slab-mib") == 0 && i + 1 < argc) {
			if (!macrdnad_gaming_parse_mib(argv[++i], &hcfg.bridge.slab_size_bytes)) {
				fprintf(stderr,
				        "[macrdnad] invalid --slab-mib '%s' (expected a size in "
				        "MiB that fits in memory)\n",
				        argv[i]);
				return 2;
			}
		} else if (strcmp(argv[i], "--gaming") == 0) {
			hcfg.bridge.slab_count = MACRDNA_GAMING_SLAB_COUNT;
			hcfg.bridge.max_slab_count = MACRDNA_GAMING_MAX_SLAB_COUNT;
			hcfg.bridge.slab_size_bytes = MACRDNA_GAMING_SLAB_SIZE_BYTES;
		} else if (strcmp(argv[i], "--irq-poll-us") == 0 && i + 1 < argc) {
			hcfg.bridge.irq_poll_us = (unsigned int)strtoul(argv[++i], NULL, 0);
		} else if (strcmp(argv[i], "--firmware-dir") == 0 && i + 1 < argc) {
			hcfg.firmware_dir = argv[++i];
		} else if (strcmp(argv[i], "--power-limit") == 0 && i + 1 < argc) {
			const char *a = argv[++i];
			char *end = NULL;
			unsigned long long v = 0;
			errno = 0;
			if (a[0] >= '0' && a[0] <= '9')
				v = strtoull(a, &end, 10);
			if (!end || *end != '\0' || errno != 0 || v < 1 || v > 2000) {
				fprintf(stderr, "[macrdnad] invalid --power-limit '%s' (expected 1..2000 W)\n", a);
				return 2;
			}
			cli_power_limit_w = (uint32_t)v;
		} else if (strcmp(argv[i], "--power-config") == 0 && i + 1 < argc) {
			power_config_arg = argv[++i];
		} else if (strcmp(argv[i], "--no-power-config") == 0) {
			use_power_config = false;
		} else if (strcmp(argv[i], "--no-overdrive") == 0) {
			hcfg.enable_overdrive = false;
		} else if (strcmp(argv[i], "--display") == 0) {
			hcfg.enable_display = true;
		} else if (strcmp(argv[i], "--no-display") == 0) {
			hcfg.enable_display = false;
		} else if (strcmp(argv[i], "--display-surface-mib") == 0 && i + 1 < argc) {
			const char *a = argv[++i];
			char *end = NULL;
			unsigned long long mb = 0;
			errno = 0;
			if (a[0] >= '0' && a[0] <= '9')
				mb = strtoull(a, &end, 10);
			if (!end || *end != '\0' || errno != 0 || mb < 1 || mb > 1024) {
				fprintf(stderr,
				        "[macrdnad] invalid --display-surface-mib '%s' (expected "
				        "1..1024)\n",
				        a);
				return 2;
			}
			display_surface_budget = (uint64_t)mb << 20;
		} else if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) {
			const char *spec = argv[++i];
			if (macrdna_parse_device_selector(spec, &hcfg.selector) != 0) {
				fprintf(stderr, "[macrdnad] invalid --device '%s' (expected auto, index:N or pci:1002:XXXX)\n", spec);
				return 2;
			}
		} else if (strcmp(argv[i], "--version") == 0) {
			printf("macrdnad %s (build %s)\n", MACRDNA_VERSION, MACRDNA_BUILD_ID);
			return 0;
		} else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
			usage(argv[0]);
			return 0;
		} else {
			usage(argv[0]);
			return 2;
		}
	}
	/* Resolve the pool the way macrdna_bridge_open() and the slab pool do, so the GTT ceiling
	 * advertised to clients is the memory the pool can really hand out. */
	struct macrdnad_gaming_pool_geometry pool;
	if (!macrdnad_gaming_resolve_pool(hcfg.bridge.slab_count, hcfg.bridge.max_slab_count,
	                                  hcfg.bridge.slab_size_bytes, &pool)) {
		fprintf(stderr, "[macrdnad] invalid DART slab configuration: slab size or pool "
		                "ceiling overflows\n");
		return 2;
	}
	if (hcfg.bridge.slab_count > MACRDNA_SLAB_MAX_SLABS ||
	    hcfg.bridge.max_slab_count > MACRDNA_SLAB_MAX_SLABS) {
		fprintf(stderr, "[macrdnad] Warning: DART slab counts are capped at %u\n",
		        (unsigned)MACRDNA_SLAB_MAX_SLABS);
	}
	hcfg.bridge.slab_count = pool.initial_slabs;
	hcfg.bridge.max_slab_count = pool.max_slabs;
	hcfg.bridge.slab_size_bytes = pool.slab_size_bytes;
	g_dart_ceiling_bytes = pool.ceiling_bytes;
	if (g_dart_ceiling_bytes > MACRDNA_DART_SAFE_CEILING_BYTES) {
		fprintf(stderr,
		        "[macrdnad] Warning: configured DART slab ceiling (%llu MiB) exceeds safe "
		        "headroom "
		        "(%llu MiB) inside Apple's ~2047 MiB DART IOVA window\n",
		        (unsigned long long)(g_dart_ceiling_bytes >> 20),
		        (unsigned long long)(MACRDNA_DART_SAFE_CEILING_BYTES >> 20));
	}

	if (!g_sock_path[0] ||
	    strlen(g_sock_path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
		fprintf(stderr, "[macrdnad] invalid socket path: %s\n", g_sock_path);
		return 2;
	}

	if (open_signal_pipe(g_stop_pipe) != 0)
		return 1;
	if (open_signal_pipe(g_diag_pipe) != 0) {
		close_signal_pipe(g_stop_pipe);
		return 1;
	}

	signal(SIGPIPE, SIG_IGN);

	struct sigaction sa_stop;
	memset(&sa_stop, 0, sizeof(sa_stop));
	sa_stop.sa_handler = stop_signal_handler;
	sigaction(SIGINT, &sa_stop, NULL);
	sigaction(SIGTERM, &sa_stop, NULL);

	struct sigaction sa_diag;
	memset(&sa_diag, 0, sizeof(sa_diag));
	sa_diag.sa_handler = diag_signal_handler;
	sigaction(SIGUSR1, &sa_diag, NULL);

	fprintf(stderr, "=== macrdnad (Zero-SIP AMD RDNA 4 Userspace Daemon) ===\n");
	fprintf(stderr, "[macrdnad] version %s build %s\n", MACRDNA_VERSION, MACRDNA_BUILD_ID);

	if (acquire_instance_lock() != 0)
		goto err_stop_pipe;

	if (macrdna_gpu_host_open(&hcfg, &host, NULL) != 0)
		goto err_lock;
	g_pdev = macrdna_gpu_host_pdev(host);
	g_display = macrdnad_display_create(macrdnad_display_rt_ops(), g_pdev, hcfg.enable_display);
	if (!g_display) {
		fprintf(stderr, "[macrdnad] Failed to initialize display dispatcher\n");
		macrdna_gpu_host_close(host);
		goto err_lock;
	}
	rt_gmc12_set_fault_notify(on_gmc12_vm_fault);
	macrdnad_display_set_surface_budget(g_display, display_surface_budget);
	if (hcfg.enable_display)
		fprintf(stderr, "[macrdnad] Display Core (DCN) and LX_SCANOUT enabled\n");

	if (macrdnad_device_init(g_pdev) != 0) {
		fprintf(stderr, "[macrdnad] Warning: KFD compute device unavailable (DRM-only mode)\n");
	} else if (macrdnad_device_adev() != NULL) {
		char cfg_path[1024];
		const char *cfg = NULL;
		cfg_path[0] = '\0';
		if (use_power_config) {
			if (power_config_arg) {
				cfg = power_config_arg;
			} else if (macrdna_power_config_default_path(cfg_path, sizeof(cfg_path)) == 0) {
				cfg = cfg_path;
			} else {
				fprintf(stderr, "[macrdnad] Warning: no power config path; persistence disabled\n");
			}
		}
		g_power = macrdnad_power_create(macrdnad_power_amdgpu_ops(), macrdnad_device_adev(),
					       cfg, cfg != NULL);
		if (!g_power) {
			fprintf(stderr, "[macrdnad] Warning: power manager unavailable\n");
		} else {
			macrdnad_power_apply_startup(g_power, cli_power_limit_w);
			struct macrdna_power_state_resp ps;
			memset(&ps, 0, sizeof(ps));
			if (macrdnad_power_get(g_power, &ps) == 0)
				fprintf(stderr, "[macrdnad] Power cap %u W (default %u, range %u..%u W)\n",
					ps.power_limit_current_w, ps.power_limit_default_w,
					ps.power_limit_min_w, ps.power_limit_max_w);
		}
	}

	if (rt_drm_info_open(g_pdev, &g_drm_info) != 0) {
		fprintf(stderr, "[macrdnad] Warning: rt_drm_info_open failed; sensor telemetry limited\n");
		g_drm_info = NULL;
	}
	g_start_ns = monotonic_ns();

	if (open_listen_socket() != 0)
		goto err_drm_info;

	struct macrdna_bridge_stats st;
	macrdna_bridge_get_stats(&st);
	fprintf(stderr,
		"[macrdnad] READY on %s (PCI %04x:%04x rev 0x%02x, DART pool=%llu MiB, used=%llu KiB)\n",
		g_sock_path, st.vendor_id, st.device_id, st.revision_id,
		(unsigned long long)(st.dart_pool_bytes >> 20),
		(unsigned long long)(st.dart_used_bytes >> 10));
	fflush(stderr);

	while (!atomic_load(&g_stopping)) {
		if (g_dump_diag) {
			g_dump_diag = 0;
			drain_pipe(g_diag_pipe[0]);
			dump_daemon_diagnostics();
		}

		struct pollfd pfds[3] = {
			{.fd = g_listen_fd, .events = POLLIN, .revents = 0},
			{.fd = g_stop_pipe[0], .events = POLLIN, .revents = 0},
			{.fd = g_diag_pipe[0], .events = POLLIN, .revents = 0},
		};
		int pr = poll(pfds, 3, -1);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			perror("[macrdnad] poll");
			break;
		}
		if (atomic_load(&g_stopping) || (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)))
			break;
		if ((pfds[2].revents & POLLIN) || g_dump_diag) {
			g_dump_diag = 0;
			drain_pipe(g_diag_pipe[0]);
			dump_daemon_diagnostics();
		}
		if (pfds[0].revents & (POLLERR | POLLNVAL)) {
			fprintf(stderr, "[macrdnad] listen socket error (revents=0x%x)\n",
				(unsigned)pfds[0].revents);
			break;
		}
		if (!(pfds[0].revents & POLLIN))
			continue;

		int cfd = accept(g_listen_fd, NULL, NULL);
		if (cfd < 0) {
			if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK ||
			    errno == ECONNABORTED)
				continue;
			if (atomic_load(&g_stopping))
				break;
			perror("[macrdnad] accept");
			break;
		}
		/* Defense in depth next to the 0600 socket mode: only this user may talk to the daemon. */
		uid_t peer_euid = (uid_t)-1;
		gid_t peer_egid = (gid_t)-1;
		if (getpeereid(cfd, &peer_euid, &peer_egid) != 0) {
			perror("[macrdnad] getpeereid");
			close(cfd);
			continue;
		}
		if (peer_euid != geteuid()) {
			fprintf(stderr, "[macrdnad] Rejecting connection from uid %u\n",
				(unsigned)peer_euid);
			close(cfd);
			continue;
		}
		struct macrdna_conn *conn = (struct macrdna_conn *)calloc(1, sizeof(*conn));
		if (!conn) {
			close(cfd);
			continue;
		}
		conn->initial_fd = cfd;
		socklen_t plen = sizeof(conn->peer_pid);
		if (getsockopt(cfd, SOL_LOCAL, LOCAL_PEERPID, &conn->peer_pid, &plen) != 0)
			conn->peer_pid = 0;
		if (conn->peer_pid > 0)
			(void)proc_name(conn->peer_pid, conn->peer_comm, sizeof(conn->peer_comm));
		if (!conn->peer_comm[0])
			snprintf(conn->peer_comm, sizeof(conn->peer_comm), "pid-%d", (int)conn->peer_pid);

		pthread_mutex_init(&conn->lx_lock, NULL);
		conn->connected_ns = monotonic_ns();
		atomic_init(&conn->ioctl_count, 0);
		atomic_init(&conn->cs_count, 0);
		atomic_init(&conn->latched_err, 0);
		atomic_store(&conn->closed, false);
		atomic_store(&conn->has_gpu_session, false);
		atomic_store(&conn->has_bar_map, false);

		pthread_mutex_lock(&g_conns_lock);
		if (g_conn_count >= MACRDNAD_MAX_CONNS) {
			pthread_mutex_unlock(&g_conns_lock);
			fprintf(stderr,
				"[macrdnad] Rejecting connection from %s (pid %d): max connections (%u) reached\n",
				conn->peer_comm, (int)conn->peer_pid, MACRDNAD_MAX_CONNS);
			pthread_mutex_destroy(&conn->lx_lock);
			close(cfd);
			free(conn);
			continue;
		}
		conn->next = g_conns;
		g_conns = conn;
		g_conn_count++;
		pthread_mutex_unlock(&g_conns_lock);

		pthread_attr_t attr;
		pthread_attr_init(&attr);
		pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
		if (pthread_create(&conn->thread, &attr, conn_thread_main, conn) != 0) {
			pthread_mutex_lock(&g_conns_lock);
			for (struct macrdna_conn **link = &g_conns; *link; link = &(*link)->next) {
				if (*link == conn) {
					*link = conn->next;
					break;
				}
			}
			g_conn_count--;
			pthread_mutex_unlock(&g_conns_lock);
			pthread_mutex_destroy(&conn->lx_lock);
			close(cfd);
			free(conn);
		}
		pthread_attr_destroy(&attr);
	}

	atomic_store(&g_stopping, true);
	fprintf(stderr, "[macrdnad] Shutting down...\n");
	if (g_listen_fd >= 0) {
		close(g_listen_fd);
		g_listen_fd = -1;
	}
	unlink(g_sock_path);

	/* Wake and drain all active client connections */
	pthread_mutex_lock(&g_conns_lock);
	for (struct macrdna_conn *c = g_conns; c; c = c->next) {
		atomic_store(&c->closed, true);
		if (c->peer)
			macrdna_peer_shutdown(c->peer);
	}
	while (g_conn_count > 0)
		pthread_cond_wait(&g_conns_cv, &g_conns_lock);
	pthread_mutex_unlock(&g_conns_lock);

	rt_lx_retire_drain();
	rt_gmc12_set_fault_notify(NULL);
	close_drm_info();
	macrdnad_display_destroy(g_display);
	g_display = NULL;
	macrdnad_power_destroy(g_power);
	g_power = NULL;
	macrdnad_device_shutdown();
	macrdna_gpu_host_dump_klog(host);

	macrdna_bridge_get_stats(&st);
	fprintf(stderr,
		"[macrdnad] Final stats: DART used=%llu KiB / peak=%llu KiB (allocs=%llu frees=%llu), IH=%llu\n",
		(unsigned long long)(st.dart_used_bytes >> 10),
		(unsigned long long)(st.dart_peak_bytes >> 10),
		(unsigned long long)st.dart_alloc_count,
		(unsigned long long)st.dart_free_count,
		(unsigned long long)st.irq_handled_count);

	macrdna_gpu_host_close(host);
	release_instance_lock();
	close_signal_pipe(g_diag_pipe);
	close_signal_pipe(g_stop_pipe);
	fprintf(stderr, "[macrdnad] Exited cleanly.\n");
	return 0;

err_drm_info:
	rt_gmc12_set_fault_notify(NULL);
	close_drm_info();
	macrdnad_display_destroy(g_display);
	g_display = NULL;
	macrdnad_power_destroy(g_power);
	g_power = NULL;
	macrdnad_device_shutdown();
	macrdna_gpu_host_close(host);
err_lock:
	release_instance_lock();
err_stop_pipe:
	close_signal_pipe(g_diag_pipe);
	close_signal_pipe(g_stop_pipe);
	return 1;
}
