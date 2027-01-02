/*
 * macrdna Stage 1b: mlg_transport_macrdna.c
 *
 * Implements mac_linuxgpu's pluggable libmlg_drm transport (struct mlg_transport
 * in libmlg_drm/include/mlg_drm.h) over macrdnad's Unix domain socket + lazy
 * SCM_RIGHTS DART slab shm_fds, plus macrdna extensions (macrdna_mlg_ext.h) for
 * libamdf's MAP_FIXED KFD mappings and live KFD sysfs materialization.
 *
 * Every mapping is made in 16 KiB client pages (macrdna_client_page.h), also by an x86_64
 * process under Rosetta 2: lengths round up to a page, MAP_FIXED addresses must be page
 * aligned and unplaced mappings are handed out page aligned.
 */

#include "macrdna_bar_trap.h"
#include "macrdna_client_page.h"
#include "macrdna_kfd_sysfs.h"
#include "macrdna_mlg_ext.h"
#include "macrdna_wire.h"
#include "mlg_transport.h"
#include <rt/lx_abi.h>

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <linux/types.h>
#include <linux/ioctl.h>
#include "mlg_uapi.h"
#include <linux/sync_file.h>

struct fixed_map_rec {
	struct fixed_map_rec *next;
	void                 *addr;
	uint64_t              span;
	uint64_t              handle;
};

struct client_session {
	struct macrdna_client *cli;
	unsigned int refs;
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct client_session *g_session = NULL;
static uint64_t g_session_gen = 0;
static _Thread_local bool g_opening_internal_sync_dev = false;
static char g_mlg_bar_ctx;

static void sync_watch_begin_session_reset(void);
static void sync_watch_end_session_reset(void);

static pthread_mutex_t      g_fixed_lock = PTHREAD_MUTEX_INITIALIZER;
static struct fixed_map_rec *g_fixed_maps = NULL;
static int *g_open_dev_fds = NULL;
static size_t g_open_dev_fd_count = 0;
static size_t g_open_dev_fd_cap = 0;
static atomic_int g_latched_err = 0;

/* Bound concurrent daemon async calls per client to MLG_LX_MAX_ASYNC, matching
 * mlg_transport_iokit.c's slot gate so high-thread-count apps (e.g. DXVK with
 * 36 compiler threads) queue cleanly instead of receiving -EAGAIN. */
static pthread_mutex_t g_slots_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_slots_free = PTHREAD_COND_INITIALIZER;
static unsigned int g_slots_used = 0;

static void async_slot_take(void)
{
	pthread_mutex_lock(&g_slots_lock);
	while (g_slots_used >= MLG_LX_MAX_ASYNC)
		pthread_cond_wait(&g_slots_free, &g_slots_lock);
	g_slots_used++;
	pthread_mutex_unlock(&g_slots_lock);
}

static void async_slot_put(void)
{
	pthread_mutex_lock(&g_slots_lock);
	assert(g_slots_used > 0);
	g_slots_used--;
	pthread_cond_signal(&g_slots_free);
	pthread_mutex_unlock(&g_slots_lock);
}

static int32_t client_call_async_slot(struct macrdna_client *cli, uint32_t op, const void *req,
                                      uint32_t req_len, void *resp, uint32_t resp_cap)
{
	async_slot_take();
	int32_t r = macrdna_client_call(cli, op, req, req_len, resp, resp_cap);
	async_slot_put();
	return r;
}

static int32_t client_call_ex_async_slot(struct macrdna_client *cli,
                                         const struct macrdna_rpc_req *rpc,
                                         struct macrdna_rpc_reply *rep)
{
	async_slot_take();
	int32_t r = macrdna_client_call_ex(cli, rpc, rep);
	async_slot_put();
	return r;
}

static void latch_client_err(const struct client_session *sess, int err)
{
	if (err == 0)
		return;
	pthread_mutex_lock(&g_lock);
	if (sess == g_session) {
		int expected = 0;
		(void)atomic_compare_exchange_strong_explicit(
			&g_latched_err, &expected, err, memory_order_acq_rel, memory_order_acquire);
	}
	pthread_mutex_unlock(&g_lock);
}

/* g_lock held. */
static bool open_dev_fd_add_locked(int fd)
{
	if (fd < 0)
		return false;
	for (size_t i = 0; i < g_open_dev_fd_count; i++) {
		if (g_open_dev_fds[i] == fd)
			return true;
	}
	if (g_open_dev_fd_count == g_open_dev_fd_cap) {
		size_t new_cap = g_open_dev_fd_cap ? g_open_dev_fd_cap * 2u : 8u;
		int *grown = (int *)realloc(g_open_dev_fds, new_cap * sizeof(*grown));
		if (!grown)
			return false;
		g_open_dev_fds = grown;
		g_open_dev_fd_cap = new_cap;
	}
	g_open_dev_fds[g_open_dev_fd_count++] = fd;
	return true;
}

/* g_lock held. Returns true iff fd was a tracked macrdna_open() descriptor. */
static bool open_dev_fd_remove_locked(int fd)
{
	for (size_t i = 0; i < g_open_dev_fd_count; i++) {
		if (g_open_dev_fds[i] == fd) {
			g_open_dev_fds[i] = g_open_dev_fds[--g_open_dev_fd_count];
			return true;
		}
	}
	return false;
}

static int wire_err_to_host_errno(int32_t err)
{
	int32_t mag = (err == INT32_MIN) ? MACRDNA_LX_EIO : (err < 0 ? -err : err);
	int he = macrdna_wire_errno(mag, MACRDNA_ERRNO_WIRE_TO_HOST);
	return he > 0 ? he : EIO;
}

/* ------------------------------------------------------------------------- */
/* Lazy macrdna Wire client session                                           */
/* ------------------------------------------------------------------------- */

static struct client_session *acquire_existing_client(void)
{
	pthread_mutex_lock(&g_lock);
	struct client_session *sess = g_session;
	if (sess)
		sess->refs++;
	pthread_mutex_unlock(&g_lock);
	return sess;
}

static void release_client(struct client_session *sess)
{
	if (!sess)
		return;
	bool destroy = false;
	pthread_mutex_lock(&g_lock);
	if (sess->refs > 0)
		sess->refs--;
	if (sess->refs == 0)
		destroy = true;
	pthread_mutex_unlock(&g_lock);
	if (destroy) {
		macrdna_client_close(sess->cli);
		free(sess);
	}
}

static struct client_session *acquire_client(int *err_out)
{
	pthread_mutex_lock(&g_lock);
	if (g_session) {
		struct client_session *sess = g_session;
		bool gone = macrdna_client_is_gone(sess->cli);
		if (!gone)
			sess->refs++;
		pthread_mutex_unlock(&g_lock);
		if (gone) {
			if (err_out)
				*err_out = -MACRDNA_LX_ENODEV;
			return NULL;
		}
		if (err_out)
			*err_out = 0;
		return sess;
	}

	struct macrdna_client *cli = NULL;
	int32_t rc = macrdna_client_open(NULL, &cli);
	if (rc != 0 || !cli) {
		pthread_mutex_unlock(&g_lock);
		if (cli)
			macrdna_client_close(cli);
		if (err_out)
			*err_out = (rc == -MACRDNA_LX_ENAMETOOLONG || rc == -MACRDNA_LX_EINVAL ||
				    rc == -MACRDNA_LX_ENOMEM)
				       ? rc
				       : -MACRDNA_LX_ENODEV;
		return NULL;
	}
	struct client_session *sess = (struct client_session *)calloc(1, sizeof(*sess));
	if (!sess) {
		pthread_mutex_unlock(&g_lock);
		macrdna_client_close(cli);
		if (err_out)
			*err_out = -MACRDNA_LX_ENOMEM;
		return NULL;
	}
	sess->cli = cli;
	sess->refs = 2u; /* 1 base ref held by g_session + 1 caller ref */
	g_session = sess;
	g_session_gen++;
	atomic_store_explicit(&g_latched_err, 0, memory_order_release);
	pthread_mutex_unlock(&g_lock);
	if (err_out)
		*err_out = 0;
	return sess;
}

/* ------------------------------------------------------------------------- */
/* BAR Fault Trap MMIO adapter (BAR0 VRAM, BAR2 doorbells, BAR5 HDP)         */
/* ------------------------------------------------------------------------- */

static int bar_rw_rpc(void *ctx, uint32_t bar, uint64_t offset,
		      uint32_t width, bool is_write, uint64_t *val)
{
	(void)ctx;
	int err = 0;
	struct client_session *sess = acquire_client(&err);
	if (!sess)
		return err;
	int r = macrdna_client_bar_rw(sess->cli, bar, offset, width, is_write, val);
	release_client(sess);
	return r;
}

/* ------------------------------------------------------------------------- */
/* Core mmap helper (supports both unplaced and MAP_FIXED placed mappings)   */
/* ------------------------------------------------------------------------- */

static int macrdna_mmap_with_cli(struct macrdna_client *cli, void *fixed_target, int fd,
                                 uint64_t offset, uint64_t length, uint32_t linux_prot,
                                 uint32_t linux_flags, void **addr_out, uint64_t *handle_out)
{

	struct macrdna_lx_mmap_req req = {
		.fd       = fd,
		.prot     = linux_prot,
		.flags    = linux_flags,
		.reserved = 0,
		.offset   = offset,
		.length   = length,
	};
	struct macrdna_rpc_req rpc = {
		.op        = MACRDNA_OP_LX_MMAP,
		.part0     = &req,
		.part0_len = sizeof(req),
	};
	struct macrdna_rpc_reply rep = {0};

	int32_t r = client_call_ex_async_slot(cli, &rpc, &rep);
	if (r != 0)
		return r;
	if (rep.status != 0) {
		free(rep.part0);
		return rep.status;
	}
	if (!rep.part0 || rep.payload_len < sizeof(struct macrdna_lx_mmap_resp)) {
		free(rep.part0);
		return -MACRDNA_LX_EIO;
	}

	struct macrdna_lx_mmap_resp resp;
	memcpy(&resp, rep.part0, sizeof(resp));
	size_t need = sizeof(resp) + (size_t)resp.nextents * sizeof(struct macrdna_mmap_extent);
	if (rep.payload_len < need || resp.nextents == 0) {
		free(rep.part0);
		return -MACRDNA_LX_EIO;
	}

	const struct macrdna_mmap_extent *ext =
		(const struct macrdna_mmap_extent *)(rep.part0 + sizeof(resp));

#if !defined(__aarch64__)
	/* The BAR fault trap emulates ARM64 load/stores only and macrdna_bar_trap_register() refuses
	 * every region elsewhere, so a BAR window cannot be served here. Fail the mapping before any
	 * address space is reserved and hand the driver's mapping back. */
	if (resp.backing == MACRDNA_RANGE_BAR) {
		free(rep.part0);
		struct macrdna_lx_munmap_req un = {.handle = resp.handle};
		(void)client_call_async_slot(cli, MACRDNA_OP_LX_MUNMAP, &un, sizeof(un), NULL, 0);
		return -MACRDNA_LX_EOPNOTSUPP;
	}
#endif

	int mac_prot = 0;
	if (linux_prot & MLG_LX_PROT_READ)
		mac_prot |= PROT_READ;
	if (linux_prot & MLG_LX_PROT_WRITE)
		mac_prot |= PROT_WRITE;

	void *mapped = MAP_FAILED;
	if (resp.backing == MACRDNA_RANGE_CPU) {
		struct macrdna_map_req mreq = {
			.fixed_target = fixed_target,
			.length       = length,
			.prot         = mac_prot,
			.flags        = fixed_target ? MACRDNA_MAP_ROLLBACK_RESTORE_NONE
						     : MACRDNA_MAP_ROLLBACK_UNMAP,
			.extents      = ext,
			.nextents     = resp.nextents,
		};
		void *va = NULL;
		if (macrdna_client_map(cli, &mreq, &va) == 0)
			mapped = va;
	} else if (resp.backing == MACRDNA_RANGE_BAR) {
		void *base = MAP_FAILED;
		if (fixed_target) {
			base = mmap(fixed_target, (size_t)length, PROT_NONE,
			            MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
		} else {
			/* Page aligned like every other unplaced client mapping. */
			void *va = NULL;
			if (macrdna_client_reserve_va((size_t)length, &va) == 0)
				base = va;
		}
		if (base != MAP_FAILED && (!fixed_target || base == fixed_target)) {
			uint64_t dst = 0;
			bool ok = true;
			for (uint32_t i = 0; i < resp.nextents; i++) {
				if (ext[i].backing != MACRDNA_RANGE_BAR ||
				    ext[i].bytes == 0 ||
				    ext[i].bytes > length - dst ||
				    ext[i].offset > UINT64_MAX - ext[i].bytes) {
					ok = false;
					break;
				}
				if (!macrdna_bar_trap_register((uintptr_t)base + dst, ext[i].bytes,
							      resp.handle, ext[i].slab_or_bar,
							      ext[i].offset, bar_rw_rpc,
							      &g_mlg_bar_ctx)) {
					ok = false;
					break;
				}
				dst += ext[i].bytes;
			}
			if (ok && dst == length) {
				mapped = base;
			} else {
				macrdna_bar_trap_unregister(resp.handle, &g_mlg_bar_ctx, NULL, NULL);
				if (!fixed_target)
					munmap(base, (size_t)length);
			}
		}
	}

	free(rep.part0);

	if (mapped == MAP_FAILED) {
		struct macrdna_lx_munmap_req un = { .handle = resp.handle };
		(void)client_call_async_slot(cli, MACRDNA_OP_LX_MUNMAP, &un, sizeof(un), NULL, 0);
		return -MACRDNA_LX_ENOMEM;
	}

	struct macrdna_lx_mmap_commit_req commit = {
		.handle    = resp.handle,
		.client_va = (uint64_t)(uintptr_t)mapped,
	};
	r = macrdna_client_call(cli, MACRDNA_OP_LX_MMAP_COMMIT, &commit, sizeof(commit), NULL, 0);
	if (r != 0) {
		macrdna_bar_trap_unregister(resp.handle, &g_mlg_bar_ctx, NULL, NULL);
		struct macrdna_lx_munmap_req un = {.handle = resp.handle};
		(void)client_call_async_slot(cli, MACRDNA_OP_LX_MUNMAP, &un, sizeof(un), NULL, 0);
		if (fixed_target != NULL) {
			(void)mmap(mapped, (size_t)length, PROT_NONE,
				   MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
		} else {
			munmap(mapped, (size_t)length);
		}
		return r;
	}

	*addr_out = mapped;
	*handle_out = resp.handle;
	return 0;
}

static int macrdna_mmap_impl(void *fixed_target, int fd, uint64_t offset, uint64_t length,
                             uint32_t linux_prot, uint32_t linux_flags, void **addr_out,
                             uint64_t *handle_out)
{
	int err = 0;
	struct client_session *sess = acquire_client(&err);
	if (!sess)
		return err;
	int r = macrdna_mmap_with_cli(sess->cli, fixed_target, fd, offset, length, linux_prot,
	                              linux_flags, addr_out, handle_out);
	release_client(sess);
	return r;
}

/* ------------------------------------------------------------------------- */
/* struct mlg_transport implementation                                       */
/* ------------------------------------------------------------------------- */

static int macrdna_open(void *ctx, uint32_t dev, uint32_t linux_flags)
{
	(void)ctx;
	int err = 0;
	struct client_session *sess = acquire_client(&err);
	if (!sess)
		return err;

	struct macrdna_lx_open_req req = { .dev = dev, .linux_flags = linux_flags };
	struct macrdna_lx_open_resp resp = {0};
	int32_t r = client_call_async_slot(sess->cli, MACRDNA_OP_LX_OPEN, &req, sizeof(req), &resp,
	                                   sizeof(resp));
	if (r < 0) {
		release_client(sess);
		return r;
	}
	if (resp.fd >= 0 && !g_opening_internal_sync_dev) {
		bool added = true;
		pthread_mutex_lock(&g_lock);
		if (g_session == sess)
			added = open_dev_fd_add_locked(resp.fd);
		pthread_mutex_unlock(&g_lock);
		if (!added) {
			struct macrdna_lx_close_req creq = {.fd = resp.fd, .reserved = 0};
			(void)client_call_async_slot(sess->cli, MACRDNA_OP_LX_CLOSE, &creq,
			                             sizeof(creq), NULL, 0);
			release_client(sess);
			return -MACRDNA_LX_ENOMEM;
		}
	}
	release_client(sess);
	return resp.fd;
}

static int macrdna_close(void *ctx, int fd)
{
	(void)ctx;
	struct client_session *sess = acquire_existing_client();

	int r = -MACRDNA_LX_ENODEV;
	if (sess && !macrdna_client_is_gone(sess->cli)) {
		struct macrdna_lx_close_req req = {.fd = fd, .reserved = 0};
		r = client_call_async_slot(sess->cli, MACRDNA_OP_LX_CLOSE, &req, sizeof(req), NULL,
		                           0);
	}
	release_client(sess);

	struct client_session *to_close = NULL;
	bool need_reset = false;
	pthread_mutex_lock(&g_lock);
	bool removed = open_dev_fd_remove_locked(fd);
	if (removed && g_open_dev_fd_count == 0 && g_session &&
	    (atomic_load_explicit(&g_latched_err, memory_order_acquire) != 0 ||
	     macrdna_client_is_gone(g_session->cli))) {
		need_reset = true;
	}
	pthread_mutex_unlock(&g_lock);

	if (need_reset) {
		sync_watch_begin_session_reset();
		pthread_mutex_lock(&g_lock);
		if (g_open_dev_fd_count == 0 && g_session &&
		    (atomic_load_explicit(&g_latched_err, memory_order_acquire) != 0 ||
		     macrdna_client_is_gone(g_session->cli))) {
			to_close = g_session;
			g_session = NULL;
			atomic_store_explicit(&g_latched_err, 0, memory_order_release);
		}
		pthread_mutex_unlock(&g_lock);
		sync_watch_end_session_reset();
	}
	release_client(to_close);
	return r;
}

static int macrdna_ioctl(void *ctx, int fd, uint32_t cmd, const void *frame, size_t frame_bytes,
			void *rbuf, size_t rbuf_cap, size_t *reply_bytes, int64_t *result,
			int async)
{
	(void)ctx;
	if (frame_bytes > MACRDNA_MAX_PAYLOAD_BYTES || rbuf_cap > MACRDNA_MAX_PAYLOAD_BYTES)
		return -MACRDNA_LX_E2BIG;
	int err = 0;
	struct client_session *sess = acquire_client(&err);
	if (!sess)
		return err;

	struct macrdna_lx_ioctl_req req = { .fd = fd, .cmd = cmd };
	struct macrdna_lx_ioctl_resp resp = {0};
	struct macrdna_rpc_req rpc = {
		.op        = MACRDNA_OP_LX_IOCTL,
		.flags     = async ? MACRDNA_FLAG_ASYNC : 0u,
		.part0     = &req,
		.part0_len = sizeof(req),
		.part1     = frame,
		.part1_len = (uint32_t)frame_bytes,
	};
	struct macrdna_rpc_reply rep = {
		.part0     = (uint8_t *)&resp,
		.part0_cap = sizeof(resp),
		.part1     = (uint8_t *)rbuf,
		.part1_cap = (uint32_t)rbuf_cap,
	};

	/* Only sleeping (async != 0) ioctls consume daemon c->slots; non-sleeping
	 * ioctls (e.g. DRM_IOCTL_SYNCOBJ_SIGNAL) run inline via rt_lx_ioctl_nosleep
	 * and must bypass the slot gate so saturated waiters cannot deadlock a signaler. */
	int32_t r = async ? client_call_ex_async_slot(sess->cli, &rpc, &rep)
	                  : macrdna_client_call_ex(sess->cli, &rpc, &rep);
	if (r != 0) {
		if (macrdna_client_is_gone(sess->cli) || r == -MACRDNA_LX_ENODEV ||
		    r == -MACRDNA_LX_ECONNRESET || r == -MACRDNA_LX_EPROTO ||
		    r == -MACRDNA_LX_ESHUTDOWN)
			latch_client_err(sess, r);
		release_client(sess);
		return r;
	}
	if (rep.status != 0) {
		if ((rep.flags & MACRDNA_FLAG_ERR_LATCHED) != 0)
			latch_client_err(sess, rep.status);
		release_client(sess);
		return rep.status;
	}
	release_client(sess);
	if (rep.payload_len < sizeof(resp))
		return -MACRDNA_LX_EIO;

	if (reply_bytes)
		*reply_bytes = rep.payload_len - sizeof(resp);
	if (result)
		*result = resp.result;
	return 0;
}

static bool frame_read_in(const uint8_t *frame, size_t frame_len, const struct mlg_lx_frame *head,
                          uint64_t va, size_t size, void *dst)
{
	for (uint32_t i = 0; i < head->nsegs; i++) {
		struct mlg_lx_segment seg;
		memcpy(&seg, frame + sizeof(*head) + (size_t)i * sizeof(seg), sizeof(seg));
		if (!(seg.dir & MLG_LX_SEG_IN))
			continue;
		if (va < seg.va || va - seg.va > seg.size || size > seg.size - (va - seg.va))
			continue;
		size_t off = (size_t)seg.data_offset + (size_t)(va - seg.va);
		if (off > frame_len || size > frame_len - off)
			return false;
		memcpy(dst, frame + off, size);
		return true;
	}
	return false;
}

static bool cs_frame_has_wait_for_submit(uint32_t cmd, const void *frame_ptr, size_t frame_bytes)
{
	if ((cmd & ~0xC0000000u) != ((uint32_t)DRM_IOCTL_AMDGPU_CS & ~0xC0000000u))
		return false;
	if (!frame_ptr || frame_bytes < sizeof(struct mlg_lx_frame))
		return true;

	const uint8_t *frame = (const uint8_t *)frame_ptr;
	struct mlg_lx_frame head;
	memcpy(&head, frame, sizeof(head));
	if (head.magic != MLG_LX_FRAME_MAGIC || head.version != MLG_LX_VERSION ||
	    head.header_bytes != sizeof(head) || head.total_bytes != frame_bytes ||
	    head.nsegs > MLG_LX_MAX_SEGMENTS ||
	    sizeof(head) + (size_t)head.nsegs * sizeof(struct mlg_lx_segment) > frame_bytes)
		return true;

	union drm_amdgpu_cs cs;
	if (!frame_read_in(frame, frame_bytes, &head, head.arg, sizeof(cs), &cs))
		return true;
	if (cs.in.num_chunks == 0)
		return false;
	if (cs.in.num_chunks > MLG_LX_MAX_SEGMENTS)
		return true;
	if (cs.in.chunks > UINT64_MAX - (uint64_t)cs.in.num_chunks * sizeof(uint64_t))
		return true;

	for (uint32_t i = 0; i < cs.in.num_chunks; i++) {
		uint64_t chunk_ptr = 0;
		if (!frame_read_in(frame, frame_bytes, &head,
		                   cs.in.chunks + (uint64_t)i * sizeof(uint64_t), sizeof(chunk_ptr),
		                   &chunk_ptr))
			return true;

		struct drm_amdgpu_cs_chunk chunk;
		if (!frame_read_in(frame, frame_bytes, &head, chunk_ptr, sizeof(chunk), &chunk))
			return true;

		if (chunk.chunk_id == AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_WAIT) {
			uint64_t chunk_bytes = (uint64_t)chunk.length_dw * 4ULL;
			size_t ent_sz = sizeof(struct drm_amdgpu_cs_chunk_syncobj);
			if (chunk_bytes % ent_sz != 0 || chunk_bytes > MLG_LX_MAX_SEGMENT_BYTES)
				return true;
			if (chunk.chunk_data > UINT64_MAX - chunk_bytes)
				return true;
			uint64_t nent = chunk_bytes / ent_sz;
			for (uint64_t j = 0; j < nent; j++) {
				struct drm_amdgpu_cs_chunk_syncobj ent;
				if (!frame_read_in(frame, frame_bytes, &head,
				                   chunk.chunk_data + j * (uint64_t)ent_sz, ent_sz,
				                   &ent))
					return true;
				if ((ent.flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) != 0)
					return true;
			}
		}
	}
	return false;
}

static bool noreply_cs_enabled(void)
{
	const char *env = getenv("MACRDNA_NOREPLY_CS");
	return !env || strcmp(env, "0") != 0;
}

static int macrdna_ioctl_noreply(void *ctx, int fd, uint32_t cmd, const void *frame,
                                 size_t frame_bytes)
{
	if (!frame || frame_bytes < sizeof(struct mlg_lx_frame))
		return -MACRDNA_LX_EINVAL;
	if (frame_bytes > MACRDNA_MAX_PAYLOAD_BYTES)
		return -MACRDNA_LX_E2BIG;

	int latched = macrdna_mlg_latched_error();
	if (latched != 0)
		return latched;

	if (!noreply_cs_enabled() || cs_frame_has_wait_for_submit(cmd, frame, frame_bytes)) {
		uint64_t out_bytes = 0;
		int chk = mlg_lx_frame_check(frame, frame_bytes, cmd, &out_bytes);
		if (chk != 0)
			return chk;
		uint64_t rcap = mlg_lx_reply_bytes(out_bytes);
		if (rcap > MACRDNA_MAX_PAYLOAD_BYTES)
			return -MACRDNA_LX_E2BIG;
		uint8_t rlocal[512];
		uint8_t *rbuf = (rcap <= sizeof(rlocal)) ? rlocal : (uint8_t *)malloc((size_t)rcap);
		if (!rbuf)
			return -MACRDNA_LX_ENOMEM;
		size_t reply_bytes = 0;
		int64_t result = 0;
		int r = macrdna_ioctl(ctx, fd, cmd, frame, frame_bytes, rbuf, (size_t)rcap,
		                      &reply_bytes, &result, 1);
		if (rbuf != rlocal)
			free(rbuf);
		if (r != 0)
			return r;
		return (result < 0) ? (int)result : 0;
	}

	int err = 0;
	struct client_session *sess = acquire_client(&err);
	if (!sess)
		return err;

	struct macrdna_lx_ioctl_req req = {.fd = fd, .cmd = cmd};
	struct macrdna_rpc_req rpc = {
		.op = MACRDNA_OP_LX_IOCTL,
		.flags = MACRDNA_FLAG_NOREPLY,
		.part0 = &req,
		.part0_len = sizeof(req),
		.part1 = frame,
		.part1_len = (uint32_t)frame_bytes,
	};

	int32_t r = macrdna_client_call_ex(sess->cli, &rpc, NULL);
	if (r != 0) {
		latch_client_err(sess, r);
		release_client(sess);
		return r;
	}
	release_client(sess);
	return 0;
}

static int macrdna_mmap(void *ctx, int fd, uint64_t offset, uint64_t length, uint32_t linux_prot,
		       uint32_t linux_flags, void **addr, uint64_t *handle)
{
	(void)ctx;
	return macrdna_mmap_impl(NULL, fd, offset, length, linux_prot, linux_flags, addr, handle);
}

static int macrdna_munmap(void *ctx, uint64_t handle, void *addr, uint64_t length)
{
	(void)ctx;
	macrdna_bar_trap_unregister(handle, &g_mlg_bar_ctx, NULL, NULL);

	int err = 0;
	int r = 0;
	bool keep_va_reserved = false;
	struct client_session *sess = acquire_client(&err);
	if (!sess) {
		r = err;
	} else {
		struct macrdna_lx_munmap_req req = {.handle = handle};
		r = client_call_async_slot(sess->cli, MACRDNA_OP_LX_MUNMAP, &req, sizeof(req), NULL,
		                           0);
		if (r != 0 && !macrdna_client_is_gone(sess->cli))
			keep_va_reserved = true;
		release_client(sess);
	}

	/* Release the client VA only after the daemon has removed the VMA from
	 * linuxu_mm (or after the daemon connection is gone); unmapping earlier
	 * lets a concurrent mmap() reuse the VA and collide with the stale VMA
	 * on MACRDNA_OP_LX_MMAP_COMMIT (-EBUSY). */
	if (!keep_va_reserved && addr && length > 0)
		munmap(addr, (size_t)length);
	return r;
}

static int macrdna_identity(void *ctx, struct mlg_pci_identity *out)
{
	(void)ctx;
	int err = 0;
	struct client_session *sess = acquire_client(&err);
	if (!sess)
		return err;

	struct macrdna_lx_identity_resp resp = {0};
	int32_t r = macrdna_client_call(sess->cli, MACRDNA_OP_LX_IDENTITY, NULL, 0, &resp,
	                                sizeof(resp));
	release_client(sess);
	if (r != 0)
		return r;

	out->domain       = resp.domain;
	out->bus          = resp.bus;
	out->dev          = resp.dev;
	out->func         = resp.func;
	out->vendor_id    = resp.vendor_id;
	out->device_id    = resp.device_id;
	out->subvendor_id = resp.subvendor_id;
	out->subdevice_id = resp.subdevice_id;
	out->revision_id  = resp.revision_id;
	return 0;
}

static int macrdna_gone(void *ctx)
{
	(void)ctx;
	struct client_session *sess = acquire_existing_client();
	if (!sess)
		return 0;
	int gone = macrdna_client_is_gone(sess->cli) ? 1 : 0;
	release_client(sess);
	return gone;
}

static int macrdna_scanout(void *ctx, const struct mlg_lx_scanout *req,
                           struct mlg_lx_scanout_state *state, int64_t *result)
{
	(void)ctx;
	if (!req || !state || !result)
		return -MACRDNA_LX_EINVAL;
	int err = 0;
	struct client_session *sess = acquire_client(&err);
	if (!sess)
		return err;

	struct macrdna_lx_scanout_req wreq;
	_Static_assert(sizeof(wreq) == sizeof(*req), "scanout req layout mismatch");
	memcpy(&wreq, req, sizeof(wreq));

	struct macrdna_lx_scanout_resp wresp;
	memset(&wresp, 0, sizeof(wresp));
	_Static_assert(sizeof(wresp.state) == sizeof(*state), "scanout state layout mismatch");
	int32_t r = macrdna_client_call(sess->cli, MACRDNA_OP_LX_SCANOUT, &wreq,
	                                (uint32_t)sizeof(wreq), &wresp, (uint32_t)sizeof(wresp));
	release_client(sess);
	if (r != 0)
		return r;
	*result = wresp.driver_result;
	memcpy(state, &wresp.state, sizeof(*state));
	return 0;
}

int mlg_default_transport(struct mlg_transport *out)
{
	if (!out)
		return -MLG_LX_EINVAL;
	memset(out, 0, sizeof(*out));
	out->open     = macrdna_open;
	out->close    = macrdna_close;
	out->ioctl    = macrdna_ioctl;
	out->mmap     = macrdna_mmap;
	out->munmap   = macrdna_munmap;
	out->identity = macrdna_identity;
	out->scanout = macrdna_scanout;
	out->gone = macrdna_gone;
	out->ioctl_noreply = macrdna_ioctl_noreply;
	return 0;
}

/* ------------------------------------------------------------------------- */
/* Public macrdna extensions (macrdna_mlg_ext.h) for libamdf/macos             */
/* ------------------------------------------------------------------------- */

static void release_fixed_maps_in_range(uintptr_t start, uintptr_t end)
{
	struct fixed_map_rec *detached = NULL;
	pthread_mutex_lock(&g_fixed_lock);
	struct fixed_map_rec **link = &g_fixed_maps;
	while (*link) {
		struct fixed_map_rec *cur = *link;
		uintptr_t cstart = (uintptr_t)cur->addr;
		uintptr_t cend = cstart + (uintptr_t)cur->span;
		if (cstart < end && cend > start) {
			*link = cur->next;
			cur->next = detached;
			detached = cur;
		} else {
			link = &cur->next;
		}
	}
	pthread_mutex_unlock(&g_fixed_lock);

	if (detached) {
		int err = 0;
		struct client_session *sess = acquire_client(&err);
		while (detached) {
			struct fixed_map_rec *cur = detached;
			detached = cur->next;
			macrdna_bar_trap_unregister(cur->handle, &g_mlg_bar_ctx, NULL, NULL);
			if (sess) {
				struct macrdna_lx_munmap_req req = {.handle = cur->handle};
				(void)client_call_async_slot(sess->cli, MACRDNA_OP_LX_MUNMAP, &req,
				                             sizeof(req), NULL, 0);
			}
			free(cur);
		}
		release_client(sess);
	}
}

void *macrdna_mlg_mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset)
{
	/* MAP_FIXED places at whole client pages, as the kernel of an arm64 process demands. An
	 * x86_64 process under Rosetta 2 would accept any 4 KiB boundary and map the driver's 16 KiB
	 * pages onto it. */
	if ((flags & MAP_FIXED) && ((uintptr_t)addr & (MACRDNA_CLIENT_PAGE_SIZE - 1u)) != 0u) {
		errno = EINVAL;
		return MAP_FAILED;
	}

	/* Anonymous reservations (e.g., PROT_NONE GPUVM VA reservations or
	 * MAP_FIXED unmap-in-place) go straight to macOS mmap(), releasing
	 * any tracked KFD/DRM fixed mappings overwritten by MAP_FIXED. */
	if (fd < 0 || (flags & MAP_ANON)) {
		if ((flags & MAP_FIXED) && addr && length > 0) {
			const size_t ps = MACRDNA_CLIENT_PAGE_SIZE;
			if (length > SIZE_MAX - (ps - 1u)) {
				errno = ENOMEM;
				return MAP_FAILED;
			}
			const size_t span = (length + (ps - 1u)) & ~(ps - 1u);
			const uintptr_t ustart = (uintptr_t)addr;
			const uintptr_t uend = (span > UINTPTR_MAX - ustart)
						       ? UINTPTR_MAX
						       : (ustart + (uintptr_t)span);
			release_fixed_maps_in_range(ustart, uend);
		}
		return mmap(addr, length, prot, flags, fd, offset);
	}

	void *fixed_target = (flags & MAP_FIXED) ? addr : NULL;
	if ((fixed_target == NULL && (flags & MAP_FIXED)) || !length ||
	    !(flags & MAP_SHARED) || (prot & ~(PROT_READ | PROT_WRITE))) {
		errno = EINVAL;
		return MAP_FAILED;
	}
	uint32_t lprot = 0;
	if (prot & PROT_READ)
		lprot |= MLG_LX_PROT_READ;
	if (prot & PROT_WRITE)
		lprot |= MLG_LX_PROT_WRITE;

	const size_t ps = MACRDNA_CLIENT_PAGE_SIZE;
	if (length > SIZE_MAX - (ps - 1u)) {
		errno = ENOMEM;
		return MAP_FAILED;
	}
	const uint64_t span = (uint64_t)((length + (ps - 1u)) & ~(ps - 1u));
	if (fixed_target) {
		const uintptr_t ustart = (uintptr_t)fixed_target;
		if (span > UINTPTR_MAX - ustart) {
			errno = ENOMEM;
			return MAP_FAILED;
		}
		/* Release any prior fixed KFD/DRM mapping at this VA before replacing. */
		release_fixed_maps_in_range(ustart, ustart + (uintptr_t)span);
	}

	void *mapped = NULL;
	uint64_t handle = 0;
	int r = macrdna_mmap_impl(fixed_target, fd, (uint64_t)offset, span, lprot,
				 MLG_LX_MAP_SHARED, &mapped, &handle);
	if (r != 0) {
		errno = wire_err_to_host_errno(r);
		return MAP_FAILED;
	}

	struct fixed_map_rec *rec = (struct fixed_map_rec *)calloc(1, sizeof(*rec));
	if (!rec) {
		if (fixed_target != NULL) {
			macrdna_bar_trap_unregister(handle, &g_mlg_bar_ctx, NULL, NULL);
			int cerr = 0;
			struct client_session *sess = acquire_client(&cerr);
			if (sess) {
				struct macrdna_lx_munmap_req un = { .handle = handle };
				(void)client_call_async_slot(sess->cli, MACRDNA_OP_LX_MUNMAP, &un,
				                             sizeof(un), NULL, 0);
				release_client(sess);
			}
			(void)mmap(mapped, (size_t)span, PROT_NONE,
			           MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
		} else {
			(void)macrdna_munmap(NULL, handle, mapped, span);
		}
		errno = ENOMEM;
		return MAP_FAILED;
	}
	rec->addr   = mapped;
	rec->span   = span;
	rec->handle = handle;
	pthread_mutex_lock(&g_fixed_lock);
	rec->next = g_fixed_maps;
	g_fixed_maps = rec;
	pthread_mutex_unlock(&g_fixed_lock);
	return mapped;
}

int macrdna_mlg_munmap(void *addr, size_t length)
{
	if (!addr || length == 0) {
		errno = EINVAL;
		return -1;
	}
	const size_t ps = MACRDNA_CLIENT_PAGE_SIZE;
	uintptr_t ustart = (uintptr_t)addr;
	/* Tracked device mappings are always 16 KiB aligned. Round length up to
	 * MACRDNA_CLIENT_PAGE_SIZE only when addr is 16 KiB aligned (preserving
	 * whole-client-page unmap semantics); for non-16 KiB host-page addresses
	 * under 4 KiB-page runtimes (Rosetta 2), round only to the host page size
	 * so adjacent leading-padding trims do not falsely overlap a tracked BO. */
	size_t gran = ps;
	if ((ustart & (ps - 1u)) != 0u) {
		long hps = sysconf(_SC_PAGESIZE);
		gran = (hps > 0 && ((size_t)hps & ((size_t)hps - 1u)) == 0u) ? (size_t)hps : 4096u;
	}
	if (length > SIZE_MAX - (gran - 1u)) {
		errno = EINVAL;
		return -1;
	}
	const uint64_t span = (uint64_t)((length + (gran - 1u)) & ~(gran - 1u));
	if (span > UINTPTR_MAX - ustart) {
		errno = EINVAL;
		return -1;
	}
	uintptr_t uend = ustart + (uintptr_t)span;

	struct fixed_map_rec *detached = NULL;
	pthread_mutex_lock(&g_fixed_lock);
	for (struct fixed_map_rec *cur = g_fixed_maps; cur; cur = cur->next) {
		uintptr_t cstart = (uintptr_t)cur->addr;
		uintptr_t cend = cstart + (uintptr_t)cur->span;
		if (cstart < uend && cend > ustart && (cstart < ustart || cend > uend)) {
			/* Reject partial sub-range unmaps of a tracked daemon VMA before
			 * mutating either side so we never punch a client VA hole while
			 * leaving the daemon VMA installed. */
			pthread_mutex_unlock(&g_fixed_lock);
			errno = EINVAL;
			return -1;
		}
	}
	struct fixed_map_rec **link = &g_fixed_maps;
	while (*link) {
		struct fixed_map_rec *cur = *link;
		uintptr_t cstart = (uintptr_t)cur->addr;
		uintptr_t cend = cstart + (uintptr_t)cur->span;
		if (cstart >= ustart && cend <= uend) {
			*link = cur->next;
			cur->next = detached;
			detached = cur;
		} else {
			link = &cur->next;
		}
	}
	pthread_mutex_unlock(&g_fixed_lock);

	if (detached) {
		int err = 0;
		bool keep_va_reserved = false;
		struct client_session *sess = acquire_client(&err);
		uintptr_t unmap_start = ustart;
		uintptr_t unmap_end = ustart + (uintptr_t)length;
		while (detached) {
			struct fixed_map_rec *cur = detached;
			detached = cur->next;
			uintptr_t cstart = (uintptr_t)cur->addr;
			uintptr_t cend = cstart + (uintptr_t)cur->span;
			if (cstart < unmap_start)
				unmap_start = cstart;
			if (cend > unmap_end)
				unmap_end = cend;
			macrdna_bar_trap_unregister(cur->handle, &g_mlg_bar_ctx, NULL, NULL);
			if (sess) {
				struct macrdna_lx_munmap_req req = { .handle = cur->handle };
				int32_t r = client_call_async_slot(sess->cli, MACRDNA_OP_LX_MUNMAP,
				                                   &req, sizeof(req), NULL, 0);
				if (r != 0 && !macrdna_client_is_gone(sess->cli))
					keep_va_reserved = true;
				if (!err)
					err = r;
			}
			free(cur);
		}
		release_client(sess);
		/* Unmap once after every daemon VMA is gone, extending through the full span
		 * of detached whole-client-page records (e.g. under Rosetta 2) without
		 * double-unmapping a range that another thread could already have re-mmapped. */
		if (!keep_va_reserved) {
			int ur = munmap((void *)unmap_start, (size_t)(unmap_end - unmap_start));
			if (ur != 0)
				return ur;
		}
		if (err != 0) {
			errno = wire_err_to_host_errno(err);
			return -1;
		}
		return 0;
	}

	if (mlg_munmap(addr, length) == 0)
		return 0;
	if (errno == EINVAL)
		return munmap(addr, length);
	return -1;
}

/* Linux CLOCK_MONOTONIC time: the clock of every DRM wait deadline. */
static uint64_t monotonic_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void sync_destroy(int dev, uint32_t handle)
{
	struct drm_syncobj_destroy ds = {.handle = handle};
	(void)mlg_ioctl(dev, DRM_IOCTL_SYNCOBJ_DESTROY, &ds);
}

/* Import the fence of the driver sync_file sync_fd into a new syncobj of dev.
 * Returns 0 with *handle, or -1 with errno set and no syncobj left behind. */
static int sync_import(int dev, int sync_fd, uint32_t *handle)
{
	struct drm_syncobj_create cr = {0};
	if (mlg_ioctl(dev, DRM_IOCTL_SYNCOBJ_CREATE, &cr) != 0)
		return -1;

	struct drm_syncobj_handle imp = {
		.handle = cr.handle,
		.flags  = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE,
		.fd     = sync_fd,
	};
	if (mlg_ioctl(dev, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &imp) != 0) {
		int e = errno;
		sync_destroy(dev, cr.handle);
		errno = e;
		return -1;
	}
	*handle = cr.handle;
	return 0;
}

static int emulate_sync_file_info(int sync_fd, struct sync_file_info *info)
{
	if (!info) {
		errno = EFAULT;
		return -1;
	}
	int dev = mlg_open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	if (dev < 0)
		return -1;

	uint32_t handle = 0;
	if (sync_import(dev, sync_fd, &handle) != 0) {
		int e = errno;
		(void)mlg_close(dev);
		errno = e;
		return -1;
	}

	struct drm_syncobj_wait w = {
		.handles = (uintptr_t)&handle,
		.timeout_nsec = 0,
		.count_handles = 1,
		.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL,
	};
	int r = mlg_ioctl(dev, DRM_IOCTL_SYNCOBJ_WAIT, &w);
	int wait_err = (r == 0) ? 0 : errno;

	sync_destroy(dev, handle);
	(void)mlg_close(dev);

	if (wait_err != 0 && wait_err != ETIME && wait_err != ETIMEDOUT) {
		errno = wait_err;
		return -1;
	}

	int32_t st = (wait_err == 0) ? 1 : 0;
	snprintf(info->name, sizeof(info->name), "macrdna_sync");
	info->status = st;
	info->flags  = 0;
	if (info->num_fences > 0 && info->sync_fence_info != 0) {
		struct sync_fence_info *fi =
			(struct sync_fence_info *)(uintptr_t)info->sync_fence_info;
		memset(fi, 0, sizeof(*fi));
		snprintf(fi->obj_name, sizeof(fi->obj_name), "macrdna_sync");
		snprintf(fi->driver_name, sizeof(fi->driver_name), "amdgpu");
		fi->status = st;
	}
	info->num_fences = 1;
	return 0;
}

int macrdna_mlg_ioctl(int fd, uint32_t linux_cmd, void *arg)
{
	if (linux_cmd == (uint32_t)SYNC_IOC_FILE_INFO)
		return emulate_sync_file_info(fd, (struct sync_file_info *)arg);
	return mlg_ioctl(fd, linux_cmd, arg);
}

int macrdna_mlg_latched_error(void)
{
	return atomic_load_explicit(&g_latched_err, memory_order_acquire);
}

int macrdna_mlg_ioctl_noreply(int fd, uint32_t cmd, const void *frame, size_t frame_bytes)
{
	int r = macrdna_ioctl_noreply(NULL, fd, cmd, frame, frame_bytes);
	if (r < 0)
		errno = wire_err_to_host_errno(r);
	return r;
}

/* ------------------------------------------------------------------------- */
/* sync_file watches: one thread and one driver wait serve every armed watch  */
/* ------------------------------------------------------------------------- */

/* The longest one DRM_IOCTL_SYNCOBJ_WAIT blocks. A watch armed while a wait is
 * in flight joins the next wait, so this also bounds how late a new fence is
 * first waited on, an expired deadline is noticed and an early reader close is
 * reaped. */
#define SYNC_WATCH_SLICE_NS (25ULL * 1000000ULL)
/* Pause after a wait fails for a reason other than a timeout, so the watcher
 * never spins on a driver that keeps refusing. */
#define SYNC_WATCH_RETRY_NS (2L * 1000000L)

struct sync_watch {
	uint32_t handle;      /* syncobj on the shared watch device */
	int wake_write_fd;    /* the reader's pipe, owned by the watch until it ends */
	uint64_t deadline_ns; /* CLOCK_MONOTONIC; UINT64_MAX never expires */
};

/* All armed watches share one render-node descriptor and one thread, started
 * with the first watch, that waits on every syncobj at once. The driver admits
 * MLG_LX_MAX_ASYNC blocking calls per client, so a thread per watch would take
 * the application's slots; this takes one, however many watches are armed.
 * Only the watcher removes a watch; registrations append. */
static struct {
	pthread_mutex_t lock;
	pthread_cond_t armed;       /* a watch was added or reset ended */
	pthread_cond_t idle;        /* watcher left ioctl or reset ended */
	int dev;                    /* the shared descriptor, -1 until first used */
	uint64_t dev_session_gen;   /* g_session_gen that owns dev */
	bool started;               /* the watcher thread exists */
	bool waiting;               /* watcher thread is currently inside mlg_ioctl */
	unsigned int reset_waiters; /* threads resetting g_session / closing dev */
	struct sync_watch *watch;
	size_t count, cap;
} g_sync = {
	.lock = PTHREAD_MUTEX_INITIALIZER,
	.armed = PTHREAD_COND_INITIALIZER,
	.idle = PTHREAD_COND_INITIALIZER,
	.dev = -1,
};

static uint64_t current_session_gen(void)
{
	pthread_mutex_lock(&g_lock);
	uint64_t gen = g_session ? g_session_gen : 0;
	pthread_mutex_unlock(&g_lock);
	return gen;
}

/* g_sync.lock held. End watch i and remove it: the reader gets a wake byte if
 * its fence signaled, then EOF in every case, and the syncobj is destroyed. */
static void sync_watch_end(size_t i, bool signaled)
{
	const struct sync_watch w = g_sync.watch[i];
	memmove(&g_sync.watch[i], &g_sync.watch[i + 1],
	        (g_sync.count - i - 1) * sizeof(g_sync.watch[0]));
	g_sync.count--;

	if (signaled) {
		const uint8_t byte = 1u;
		ssize_t n;
		do {
			n = write(w.wake_write_fd, &byte, 1);
		} while (n < 0 &&
		         errno == EINTR); /* EPIPE: the reader just left, nothing to wake */
	}
	(void)close(w.wake_write_fd);
	sync_destroy(g_sync.dev, w.handle);
}

/* g_sync.lock held. A reader that closed its end before the fence signaled has
 * nobody left to wake: end its watch now instead of waiting the fence out. */
static void sync_watch_reap_readers(void)
{
	for (size_t i = 0; i < g_sync.count;) {
		struct pollfd p = {.fd = g_sync.watch[i].wake_write_fd, .events = POLLOUT};
		if (poll(&p, 1, 0) > 0 && (p.revents & (POLLHUP | POLLERR)))
			sync_watch_end(i, false);
		else
			i++;
	}
}

/* g_sync.lock held. End, without a wake byte, every watch past its deadline. */
static void sync_watch_expire(uint64_t now)
{
	for (size_t i = 0; i < g_sync.count;) {
		if (g_sync.watch[i].deadline_ns <= now)
			sync_watch_end(i, false);
		else
			i++;
	}
}

/* One non-blocking look at a syncobj: 0 once its fence has signaled, else the
 * errno (ETIME while it is pending). Restarts after EINTR. */
static int sync_poll(int dev, uint32_t handle)
{
	struct drm_syncobj_wait one = {
		.handles = (uintptr_t)&handle,
		.timeout_nsec = 0,
		.count_handles = 1,
	};
	for (;;) {
		if (mlg_ioctl(dev, DRM_IOCTL_SYNCOBJ_WAIT, &one) == 0)
			return 0;
		if (errno != EINTR)
			return errno;
	}
}

/* g_sync.lock held. Settle each watch on its own with non-blocking looks, which
 * take no async slot: a signaled fence wakes its reader, a syncobj the driver
 * rejects ends, and so does an expired deadline. */
static void sync_watch_settle(uint64_t now)
{
	for (size_t i = 0; i < g_sync.count;) {
		int err = sync_poll(g_sync.dev, g_sync.watch[i].handle);
		if ((err == ETIME || err == ETIMEDOUT) && g_sync.watch[i].deadline_ns > now)
			i++;
		else
			sync_watch_end(i, err == 0);
	}
}

/* g_sync.lock held. The wait failed for a reason other than a timeout or a
 * signal: most often EAGAIN, every async slot taken. Ask each syncobj on its
 * own, then pause so a driver that keeps refusing is not spun on. */
static void sync_wait_failed(void)
{
	sync_watch_settle(monotonic_ns());
	pthread_mutex_unlock(&g_sync.lock);
	(void)nanosleep(&(struct timespec){.tv_nsec = SYNC_WATCH_RETRY_NS}, NULL);
	pthread_mutex_lock(&g_sync.lock);
}

static void *sync_watch_thread(void *unused)
{
	(void)unused;
	uint32_t *handles = NULL; /* the armed syncobjs, copied for one wait */
	size_t room = 0;

	pthread_mutex_lock(&g_sync.lock);
	for (;;) {
		while (g_sync.count == 0 || g_sync.reset_waiters > 0)
			pthread_cond_wait(&g_sync.armed, &g_sync.lock);

		sync_watch_reap_readers();
		if (g_sync.count == 0)
			continue;
		if (g_sync.count > room) {
			uint32_t *grown = (uint32_t *)realloc(handles, g_sync.cap * sizeof(*grown));
			if (!grown) { /* they cannot be waited on: end them all as if timed out */
				while (g_sync.count > 0)
					sync_watch_end(0, false);
				continue;
			}
			handles = grown;
			room = g_sync.cap;
		}

		const int dev = g_sync.dev;
		const size_t n = g_sync.count;
		uint64_t until = monotonic_ns() + SYNC_WATCH_SLICE_NS;
		for (size_t i = 0; i < n; i++) {
			handles[i] = g_sync.watch[i].handle;
			if (g_sync.watch[i].deadline_ns < until)
				until = g_sync.watch[i].deadline_ns;
		}
		struct drm_syncobj_wait w = {
			.handles = (uintptr_t)handles,
			.timeout_nsec = (int64_t)until,
			.count_handles = (uint32_t)n,
			.flags = 0, /* return when any one signals */
		};

		g_sync.waiting = true;
		pthread_mutex_unlock(&g_sync.lock);
		int r = mlg_ioctl(dev, DRM_IOCTL_SYNCOBJ_WAIT, &w);
		int err = (r == 0) ? 0 : errno;
		pthread_mutex_lock(&g_sync.lock);
		g_sync.waiting = false;
		if (g_sync.reset_waiters > 0) {
			pthread_cond_broadcast(&g_sync.idle);
			continue;
		}

		/* Registrations only append, so the first n watches are the ones that were waited on. */
		if (err == 0 && w.first_signaled < n) {
			sync_watch_end(w.first_signaled, true);
		} else if (err == ETIME || err == ETIMEDOUT) {
			sync_watch_expire(monotonic_ns());
		} else if (err != EINTR) {
			sync_wait_failed();
		}
	}
	return NULL;
}

static bool sync_watch_grow(void)
{
	size_t cap = g_sync.cap ? g_sync.cap * 2 : 8;
	struct sync_watch *grown = (struct sync_watch *)realloc(g_sync.watch, cap * sizeof(*grown));
	if (!grown)
		return false;
	g_sync.watch = grown;
	g_sync.cap = cap;
	return true;
}

/* Drain any armed watches and close the internal watcher fd before tearing down
 * a gone or error-latched g_session, preserving g_sync.lock -> g_lock order. */
static void sync_watch_begin_session_reset(void)
{
	pthread_mutex_lock(&g_sync.lock);
	g_sync.reset_waiters++;
	while (g_sync.waiting)
		pthread_cond_wait(&g_sync.idle, &g_sync.lock);
	while (g_sync.count > 0)
		sync_watch_end(0, false);
	int dev = g_sync.dev;
	g_sync.dev = -1;
	g_sync.dev_session_gen = 0;
	pthread_mutex_unlock(&g_sync.lock);
	if (dev >= 0)
		(void)mlg_close(dev);
}

static void sync_watch_end_session_reset(void)
{
	pthread_mutex_lock(&g_sync.lock);
	assert(g_sync.reset_waiters > 0);
	g_sync.reset_waiters--;
	pthread_cond_broadcast(&g_sync.idle);
	pthread_cond_broadcast(&g_sync.armed);
	pthread_mutex_unlock(&g_sync.lock);
}

/* g_sync.lock held. Import sync_fd's fence into a syncobj of the shared
 * device, make sure the watcher runs, and add the watch. */
static int sync_watch_arm(int sync_fd, struct sync_watch *w)
{
	while (g_sync.reset_waiters > 0)
		pthread_cond_wait(&g_sync.idle, &g_sync.lock);

	const uint64_t gen = current_session_gen();
	if (g_sync.dev >= 0 && g_sync.count == 0 && gen != 0 && g_sync.dev_session_gen != gen) {
		int stale = g_sync.dev;
		g_sync.dev = -1;
		g_sync.dev_session_gen = 0;
		pthread_mutex_unlock(&g_sync.lock);
		(void)mlg_close(stale);
		pthread_mutex_lock(&g_sync.lock);
		while (g_sync.reset_waiters > 0)
			pthread_cond_wait(&g_sync.idle, &g_sync.lock);
	}

	if (g_sync.dev < 0) {
		g_opening_internal_sync_dev = true;
		int fd = mlg_open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
		g_opening_internal_sync_dev = false;
		if (fd < 0)
			return -1;
		g_sync.dev = fd;
		g_sync.dev_session_gen = current_session_gen();
	}
	if (sync_import(g_sync.dev, sync_fd, &w->handle) != 0)
		return -1;

	int err = 0;
	if (g_sync.count == g_sync.cap && !sync_watch_grow()) {
		err = ENOMEM;
	} else if (!g_sync.started) {
		pthread_attr_t attr;
		pthread_t th;
		pthread_attr_init(&attr);
		pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
		err = pthread_create(&th, &attr, sync_watch_thread, NULL);
		pthread_attr_destroy(&attr);
		g_sync.started = (err == 0);
	}
	if (err != 0) {
		sync_destroy(g_sync.dev, w->handle);
		errno = err;
		return -1;
	}
	g_sync.watch[g_sync.count++] = *w;
	pthread_cond_signal(&g_sync.armed);
	return 0;
}

int macrdna_mlg_sync_file_watch(int driver_sync_fd, int wake_write_fd, uint64_t timeout_ns)
{
	if (driver_sync_fd < 0 || wake_write_fd < 0) {
		errno = EINVAL;
		return -1;
	}
	/* Waking a reader that already left must fail with EPIPE, never raise
	 * SIGPIPE in the host application. This also rejects an unusable descriptor. */
	if (fcntl(wake_write_fd, F_SETNOSIGPIPE, 1) != 0)
		return -1;

	const uint64_t now = monotonic_ns();
	struct sync_watch w = {
		.wake_write_fd = wake_write_fd,
		.deadline_ns = (timeout_ns >= UINT64_MAX - now) ? UINT64_MAX : now + timeout_ns,
	};
	pthread_mutex_lock(&g_sync.lock);
	int rc = sync_watch_arm(driver_sync_fd, &w);
	int saved = errno;
	pthread_mutex_unlock(&g_sync.lock);
	errno = saved;
	return rc;
}

int macrdna_mlg_materialize_kfd_sysfs(char *dir_out, size_t dir_cap, uint32_t *gpu_id_out)
{
	if (!dir_out || dir_cap < 32) {
		errno = EINVAL;
		return -1;
	}
	int err = 0;
	struct client_session *sess = acquire_client(&err);
	if (!sess) {
		errno = wire_err_to_host_errno(err);
		return -1;
	}
	struct macrdna_rpc_req rpc = { .op = MACRDNA_OP_LX_KFD_TOPOLOGY };
	struct macrdna_rpc_reply rep = {0};
	int32_t r = macrdna_client_call_ex(sess->cli, &rpc, &rep);
	release_client(sess);
	if (r != 0 || rep.status != 0 || !rep.part0 ||
	    rep.payload_len < sizeof(struct macrdna_lx_kfd_topology_resp)) {
		free(rep.part0);
		int32_t werr = r ? r : (rep.status ? rep.status : -MACRDNA_LX_EIO);
		errno = wire_err_to_host_errno(werr);
		return -1;
	}

	int rc = macrdna_kfd_sysfs_materialize(rep.part0, rep.payload_len,
					      dir_out, dir_cap, gpu_id_out);
	int saved = errno;
	free(rep.part0);
	errno = saved;
	return rc;
}

void macrdna_mlg_cleanup_kfd_sysfs(const char *dir)
{
	macrdna_kfd_sysfs_cleanup(dir);
}
