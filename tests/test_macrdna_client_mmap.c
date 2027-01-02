/*
 * Offline test of the client mapping contract of the Path 1 transport, against a mock macrdnad
 * on a private Unix socket. The driver and the DART slab pool work in 16 KiB pages and an
 * x86_64 client runs under Rosetta 2 with 4 KiB pages, so:
 *   - the length mlg_mmap() (libmlg_drm, built with macrdna_client_page.h) and macrdna_mlg_mmap()
 *     send the driver is a whole number of 16 KiB pages, whatever the host page is
 *   - an unplaced mapping starts on a 16 KiB boundary and unmaps in full
 *   - macrdna_mlg_mmap() places at 16 KiB boundaries only, and macrdna_mlg_munmap() releases
 *     every page of a mapping whatever length the caller passes
 *   - a BAR window is served on arm64 and refused with EOPNOTSUPP elsewhere, where no fault
 *     handler can emulate its accesses, and the driver's mapping is handed back
 * The suite is built natively with ASan/UBSan and as x86_64 to run under Rosetta 2.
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
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(c)                                                                                   \
	do {                                                                                       \
		if (!(c)) {                                                                        \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c);      \
			abort();                                                                   \
		}                                                                                  \
	} while (0)

/* The test's own copy of the host's page size, so it checks the contract and not the library constant. */
#define CLIENT_PAGE 16384u

#define SLAB_BYTES (1u << 20)
#define DAEMON_FD 7
#define MAX_VMAS 256u

struct mock_vma {
	bool in_use;
	bool committed;
	uint64_t handle;
	uint64_t length;
	uint64_t va;
};

struct held_ioctl {
	struct macrdna_peer *peer;
	uint32_t op;
	uint32_t req_id;
	uint8_t *rbuf;
	uint32_t rlen;
};

/* ------------------------------------------------------------------------- */
/* A mock macrdnad: one slab, one client, the requests that map and unmap     */
/* ------------------------------------------------------------------------- */

static struct {
	char sock_path[104];
	int listen_fd;
	int slab_fd;
	uint8_t *slab;            /* the daemon's own view of the slab */
	_Atomic uint32_t backing; /* what the next LX_MMAP reply describes */
	_Atomic bool check_mapped_on_munmap;
	_Atomic bool hold_async_ioctls;
	_Atomic uint32_t mmaps, commits, munmaps, ebusy_collisions, unmapped_before_rpc;
	_Atomic uint32_t held_async_count, sync_ioctl_count;
	_Atomic uint64_t last_length, last_handle, last_commit_va, last_munmap_handle;
	uint64_t next_handle;                           /* serving thread only */
	struct mock_vma vmas[MAX_VMAS];                 /* serving thread only */
	struct held_ioctl held[MLG_LX_MAX_ASYNC + 16u]; /* serving thread only */
	size_t held_len;                                /* serving thread only */
} dmn = {.listen_fd = -1, .slab_fd = -1};

static bool range_is_free(void *addr, size_t len);

static int dmn_va_to_slab(void *ctx, const void *va, uint32_t *slab_id, uint64_t *off,
                          uint64_t *rem)
{
	(void)ctx;
	(void)va;
	(void)slab_id;
	(void)off;
	(void)rem;
	return -1;
}

static int dmn_slab_fd(void *ctx, uint32_t slab_id, size_t *size)
{
	(void)ctx;
	if (slab_id != 0u)
		return -1;
	*size = SLAB_BYTES;
	return dmn.slab_fd;
}

static void dmn_reply(struct macrdna_peer *peer, const struct macrdna_msg_hdr *hdr, int32_t status,
                      const void *payload, uint32_t len)
{
	(void)macrdna_peer_reply_simple(peer, hdr->op, hdr->req_id, status, payload, len);
}

static void dmn_on_request(struct macrdna_peer *peer, const struct macrdna_msg_hdr *hdr,
                           const uint8_t *payload, void *ctx)
{
	(void)ctx;
	switch (hdr->op) {
	case MACRDNA_OP_LX_OPEN: {
		struct macrdna_lx_open_resp resp = {.fd = DAEMON_FD};
		dmn_reply(peer, hdr, 0, &resp, sizeof(resp));
		return;
	}
	case MACRDNA_OP_LX_CLOSE:
		dmn_reply(peer, hdr, 0, NULL, 0);
		return;
	case MACRDNA_OP_LX_MMAP: {
		struct macrdna_lx_mmap_req rq;
		if (hdr->payload_len < sizeof(rq)) {
			dmn_reply(peer, hdr, -MACRDNA_LX_EINVAL, NULL, 0);
			return;
		}
		memcpy(&rq, payload, sizeof(rq));
		atomic_store(&dmn.last_length, rq.length);
		atomic_fetch_add(&dmn.mmaps, 1u);
		/* The driver maps whole 16 KiB pages and nothing else. */
		if (rq.length == 0u || (rq.length & (CLIENT_PAGE - 1u)) != 0u ||
		    rq.length > SLAB_BYTES) {
			dmn_reply(peer, hdr, -MACRDNA_LX_EINVAL, NULL, 0);
			return;
		}
		const uint32_t backing = atomic_load(&dmn.backing);
		const uint64_t handle = ++dmn.next_handle;
		atomic_store(&dmn.last_handle, handle);
		for (size_t i = 0; i < MAX_VMAS; i++) {
			if (!dmn.vmas[i].in_use) {
				dmn.vmas[i].in_use = true;
				dmn.vmas[i].committed = false;
				dmn.vmas[i].handle = handle;
				dmn.vmas[i].length = rq.length;
				dmn.vmas[i].va = 0;
				break;
			}
		}
		struct macrdna_lx_mmap_resp resp = {
			.handle = handle,
			.length = rq.length,
			.backing = backing,
			.nextents = 1,
		};
		struct macrdna_mmap_extent ext = {
			.backing = backing,
			.slab_or_bar = 0,
			.offset = 0,
			.bytes = rq.length,
		};
		struct macrdna_reply_spec rs = {
			.op = hdr->op,
			.req_id = hdr->req_id,
			.part0 = &resp,
			.part0_len = sizeof(resp),
			.part1 = &ext,
			.part1_len = sizeof(ext),
			.slab_mask = backing == MACRDNA_RANGE_CPU ? 1u : 0u,
		};
		(void)macrdna_peer_reply(peer, &rs);
		return;
	}
	case MACRDNA_OP_LX_MMAP_COMMIT: {
		struct macrdna_lx_mmap_commit_req rq;
		if (hdr->payload_len < sizeof(rq)) {
			dmn_reply(peer, hdr, -MACRDNA_LX_EINVAL, NULL, 0);
			return;
		}
		memcpy(&rq, payload, sizeof(rq));
		struct mock_vma *self = NULL;
		for (size_t i = 0; i < MAX_VMAS; i++) {
			if (dmn.vmas[i].in_use && dmn.vmas[i].handle == rq.handle) {
				self = &dmn.vmas[i];
				break;
			}
		}
		if (self) {
			const uint64_t ns = rq.client_va;
			const uint64_t ne = ns + self->length;
			for (size_t i = 0; i < MAX_VMAS; i++) {
				const struct mock_vma *o = &dmn.vmas[i];
				if (!o->in_use || !o->committed || o == self)
					continue;
				if (ns < o->va + o->length && ne > o->va) {
					atomic_fetch_add(&dmn.ebusy_collisions, 1u);
					dmn_reply(peer, hdr, -MACRDNA_LX_EBUSY, NULL, 0);
					return;
				}
			}
			self->va = ns;
			self->committed = true;
		}
		atomic_store(&dmn.last_commit_va, rq.client_va);
		atomic_fetch_add(&dmn.commits, 1u);
		dmn_reply(peer, hdr, 0, NULL, 0);
		return;
	}
	case MACRDNA_OP_LX_IOCTL: {
		struct macrdna_lx_ioctl_req rq;
		CHECK(hdr->payload_len >= sizeof(rq));
		memcpy(&rq, payload, sizeof(rq));
		const uint8_t *frame = payload + sizeof(rq);
		const size_t frame_bytes = hdr->payload_len - sizeof(rq);
		uint64_t out_bytes = 0;
		CHECK(mlg_lx_frame_check(frame, frame_bytes, rq.cmd, &out_bytes) == 0);
		const uint64_t rcap = mlg_lx_reply_bytes(out_bytes);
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
			(const struct mlg_lx_segment *)(frame + sizeof(*fhead));
		for (uint32_t i = 0; i < fhead->nsegs; i++) {
			if (segs[i].dir & MLG_LX_SEG_OUT)
				rh.out_segments++;
		}
		memcpy(rbuf, &rh, sizeof(rh));
		struct macrdna_lx_ioctl_resp resp = {.result = 0};
		if ((hdr->flags & MACRDNA_FLAG_ASYNC) != 0u &&
		    atomic_load(&dmn.hold_async_ioctls)) {
			CHECK(dmn.held_len < sizeof(dmn.held) / sizeof(dmn.held[0]));
			dmn.held[dmn.held_len].peer = peer;
			dmn.held[dmn.held_len].op = hdr->op;
			dmn.held[dmn.held_len].req_id = hdr->req_id;
			dmn.held[dmn.held_len].rbuf = rbuf;
			dmn.held[dmn.held_len].rlen = (uint32_t)rcap;
			dmn.held_len++;
			atomic_fetch_add(&dmn.held_async_count, 1u);
			return;
		}
		struct macrdna_reply_spec rs = {
			.op = hdr->op,
			.req_id = hdr->req_id,
			.part0 = &resp,
			.part0_len = sizeof(resp),
			.part1 = rbuf,
			.part1_len = (uint32_t)rcap,
		};
		if ((hdr->flags & MACRDNA_FLAG_ASYNC) == 0u) {
			atomic_fetch_add(&dmn.sync_ioctl_count, 1u);
			(void)macrdna_peer_reply(peer, &rs);
			free(rbuf);
			for (size_t i = 0; i < dmn.held_len; i++) {
				struct macrdna_reply_spec hrs = {
					.op = dmn.held[i].op,
					.req_id = dmn.held[i].req_id,
					.part0 = &resp,
					.part0_len = sizeof(resp),
					.part1 = dmn.held[i].rbuf,
					.part1_len = dmn.held[i].rlen,
				};
				(void)macrdna_peer_reply(dmn.held[i].peer, &hrs);
				free(dmn.held[i].rbuf);
			}
			dmn.held_len = 0;
			return;
		}
		(void)macrdna_peer_reply(peer, &rs);
		free(rbuf);
		return;
	}
	case MACRDNA_OP_LX_MUNMAP: {
		struct macrdna_lx_munmap_req rq;
		if (hdr->payload_len < sizeof(rq)) {
			dmn_reply(peer, hdr, -MACRDNA_LX_EINVAL, NULL, 0);
			return;
		}
		memcpy(&rq, payload, sizeof(rq));
		for (size_t i = 0; i < MAX_VMAS; i++) {
			if (dmn.vmas[i].in_use && dmn.vmas[i].handle == rq.handle) {
				if (atomic_load(&dmn.check_mapped_on_munmap) &&
				    dmn.vmas[i].committed) {
					if (range_is_free((void *)(uintptr_t)dmn.vmas[i].va,
					                  (size_t)dmn.vmas[i].length))
						atomic_fetch_add(&dmn.unmapped_before_rpc, 1u);
				}
				dmn.vmas[i].in_use = false;
				dmn.vmas[i].committed = false;
				break;
			}
		}
		atomic_store(&dmn.last_munmap_handle, rq.handle);
		atomic_fetch_add(&dmn.munmaps, 1u);
		dmn_reply(peer, hdr, 0, NULL, 0);
		return;
	}
	default:
		dmn_reply(peer, hdr, -MACRDNA_LX_ENOTTY, NULL, 0);
		return;
	}
}

static void *dmn_thread(void *unused)
{
	(void)unused;
	int fd = accept(dmn.listen_fd, NULL, NULL);
	if (fd >= 0) {
		static const struct macrdna_peer_callbacks cb = {.on_request = dmn_on_request};
		const struct macrdna_slab_ops ops = {
			.va_to_slab = dmn_va_to_slab,
			.slab_fd = dmn_slab_fd,
		};
		(void)macrdna_peer_serve(fd, &ops, &cb, NULL);
	}
	return NULL;
}

static void dmn_cleanup(void)
{
	if (dmn.sock_path[0] != '\0')
		(void)unlink(dmn.sock_path);
}

static void dmn_start(void)
{
	snprintf(dmn.sock_path, sizeof(dmn.sock_path), "/tmp/macrdna_cmmap_%d.sock", (int)getpid());
	(void)unlink(dmn.sock_path);
	CHECK(atexit(dmn_cleanup) == 0);

	char shm[64];
	snprintf(shm, sizeof(shm), "/macrdna_cmmap_%d", (int)getpid());
	(void)shm_unlink(shm);
	dmn.slab_fd = shm_open(shm, O_CREAT | O_RDWR | O_EXCL, 0600);
	CHECK(dmn.slab_fd >= 0);
	(void)shm_unlink(shm);
	CHECK(ftruncate(dmn.slab_fd, (off_t)SLAB_BYTES) == 0);
	dmn.slab = (uint8_t *)mmap(NULL, SLAB_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED,
	                           dmn.slab_fd, 0);
	CHECK(dmn.slab != (uint8_t *)MAP_FAILED);

	dmn.listen_fd = macrdna_wire_listen_unix(dmn.sock_path, 1);
	CHECK(dmn.listen_fd >= 0);
	CHECK(setenv("MACRDNA_SOCKET", dmn.sock_path, 1) == 0);

	pthread_t thread;
	CHECK(pthread_create(&thread, NULL, dmn_thread, NULL) == 0);
	CHECK(pthread_detach(thread) == 0);
}

/* ------------------------------------------------------------------------- */
/* Helpers                                                                    */
/* ------------------------------------------------------------------------- */

static bool client_page_aligned(const void *p)
{
	return ((uintptr_t)p & (CLIENT_PAGE - 1u)) == 0u;
}

/* Whether [addr, addr + len) is entirely unmapped: without MAP_FIXED, mmap() lands a hinted
 * range exactly there only when all of it is free. */
static bool range_is_free(void *addr, size_t len)
{
	void *p = mmap(addr, len, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
	CHECK(p != MAP_FAILED);
	const bool is_free = (p == addr);
	CHECK(munmap(p, len) == 0);
	return is_free;
}

/* ------------------------------------------------------------------------- */
/* Tests                                                                      */
/* ------------------------------------------------------------------------- */

/* libmlg_drm rounds with getpagesize(), which macrdna_client_page.h answers with 16 KiB. */
static void test_mlg_mmap_sends_whole_client_pages(void)
{
	atomic_store(&dmn.backing, MACRDNA_RANGE_CPU);
	const int fd = mlg_open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	CHECK(fd == DAEMON_FD);

	static const struct {
		size_t length, span;
	} cases[] = {
		{1u, 16384u}, {4096u, 16384u}, {16384u, 16384u}, {16385u, 32768u}, {40000u, 49152u},
	};
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		const uint32_t munmaps = atomic_load(&dmn.munmaps);
		uint8_t *p = (uint8_t *)mlg_mmap(NULL, cases[i].length, PROT_READ | PROT_WRITE,
		                                 MAP_SHARED, fd, 0);
		CHECK(p != (uint8_t *)MAP_FAILED);
		CHECK(atomic_load(&dmn.last_length) == cases[i].span);
		CHECK(atomic_load(&dmn.last_commit_va) == (uint64_t)(uintptr_t)p);
		CHECK(client_page_aligned(p));

		/* The mapping covers the whole span and is the daemon's slab, not private memory. */
		p[cases[i].span - 1u] = 0x5A;
		CHECK(dmn.slab[cases[i].span - 1u] == 0x5A);

		CHECK(mlg_munmap(p, cases[i].length) == 0);
		CHECK(atomic_load(&dmn.munmaps) == munmaps + 1u);
		CHECK(atomic_load(&dmn.last_munmap_handle) == atomic_load(&dmn.last_handle));
		CHECK(range_is_free(p, cases[i].span));
	}
	CHECK(mlg_close(fd) == 0);
	printf("[PASS] mlg_mmap_sends_whole_client_pages\n");
}

#define SWEEP 48u

static void test_unplaced_mappings_are_client_page_aligned(void)
{
	atomic_store(&dmn.backing, MACRDNA_RANGE_CPU);
	const int fd = mlg_open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	CHECK(fd == DAEMON_FD);

	void *filler[SWEEP];
	uint8_t *map[SWEEP];
	size_t len[SWEEP];
	for (size_t i = 0; i < SWEEP; i++) {
		/* A 4 KiB reservation kept alive moves where the next plain mmap() lands by 4 KiB, so
		 * an implementation that leaves the placement to mmap() meets every residue. */
		filler[i] = mmap(NULL, 4096u, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
		CHECK(filler[i] != MAP_FAILED);
		len[i] = (size_t)CLIENT_PAGE * (1u + (i % 3u));
		map[i] = (uint8_t *)mlg_mmap(NULL, len[i], PROT_READ | PROT_WRITE, MAP_SHARED, fd,
		                             0);
		CHECK(map[i] != (uint8_t *)MAP_FAILED);
		CHECK(client_page_aligned(map[i]));
	}
	for (size_t i = 0; i < SWEEP; i++) {
		CHECK(mlg_munmap(map[i], len[i]) == 0);
		CHECK(munmap(filler[i], 4096u) == 0);
	}
	CHECK(mlg_close(fd) == 0);
	printf("[PASS] unplaced_mappings_are_client_page_aligned\n");
}

static void test_placed_mappings_take_whole_client_pages(void)
{
	atomic_store(&dmn.backing, MACRDNA_RANGE_CPU);

	/* A host reservation with room for a 16 KiB aligned window; its own address may be only
	 * 4 KiB aligned under Rosetta 2. */
	const size_t res_len = 6u * CLIENT_PAGE;
	uint8_t *res = (uint8_t *)macrdna_mlg_mmap(NULL, res_len, PROT_NONE, MAP_PRIVATE | MAP_ANON,
	                                           -1, 0);
	CHECK(res != (uint8_t *)MAP_FAILED);
	uint8_t *window =
		(uint8_t *)(((uintptr_t)res + CLIENT_PAGE - 1u) & ~(uintptr_t)(CLIENT_PAGE - 1u)) +
		CLIENT_PAGE;

	/* 100 bytes are one whole page to the driver, placed where the caller asked. */
	uint8_t *m = (uint8_t *)macrdna_mlg_mmap(window, 100, PROT_READ | PROT_WRITE,
	                                         MAP_SHARED | MAP_FIXED, DAEMON_FD, 0);
	CHECK(m == window);
	CHECK(atomic_load(&dmn.last_length) == CLIENT_PAGE);
	CHECK(atomic_load(&dmn.last_commit_va) == (uint64_t)(uintptr_t)window);
	m[CLIENT_PAGE - 1u] = 0xC3;
	CHECK(dmn.slab[CLIENT_PAGE - 1u] == 0xC3);

	/* An address on a 4 KiB boundary only is not a MAP_FIXED address, for a driver mapping or
	 * an anonymous one, and the driver is not bothered with it. */
	const uint32_t mmaps = atomic_load(&dmn.mmaps);
	errno = 0;
	CHECK(macrdna_mlg_mmap(window + 4096u, CLIENT_PAGE, PROT_READ | PROT_WRITE,
	                       MAP_SHARED | MAP_FIXED, DAEMON_FD, 0) == MAP_FAILED);
	CHECK(errno == EINVAL);
	errno = 0;
	CHECK(macrdna_mlg_mmap(window + 4096u, 4096u, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED,
	                       -1, 0) == MAP_FAILED);
	CHECK(errno == EINVAL);
	CHECK(atomic_load(&dmn.mmaps) == mmaps);

	/* The unmap takes the caller's length and still releases the whole page. */
	const uint32_t munmaps = atomic_load(&dmn.munmaps);
	CHECK(macrdna_mlg_munmap(window, 100) == 0);
	CHECK(atomic_load(&dmn.munmaps) == munmaps + 1u);
	CHECK(range_is_free(window, CLIENT_PAGE));

	/* A superset unmap of the reservation releases a mapping placed in it. */
	m = (uint8_t *)macrdna_mlg_mmap(window, 100, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED,
	                                DAEMON_FD, 0);
	CHECK(m == window);
	CHECK(macrdna_mlg_munmap(res, res_len) == 0);
	CHECK(atomic_load(&dmn.munmaps) == munmaps + 2u);
	CHECK(range_is_free(res, res_len));
	printf("[PASS] placed_mappings_take_whole_client_pages\n");
}

static void test_bar_window_is_served_only_where_it_can_be_emulated(void)
{
	atomic_store(&dmn.backing, MACRDNA_RANGE_BAR);
	const int fd = mlg_open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	CHECK(fd == DAEMON_FD);

	const uint32_t commits = atomic_load(&dmn.commits);
	const uint32_t munmaps = atomic_load(&dmn.munmaps);
#if defined(__aarch64__)
	/* The window is a PROT_NONE page the fault trap serves; it is never touched here. */
	uint8_t *p =
		(uint8_t *)macrdna_mlg_mmap(NULL, 100, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	CHECK(p != (uint8_t *)MAP_FAILED);
	CHECK(client_page_aligned(p));
	CHECK(atomic_load(&dmn.commits) == commits + 1u);
	CHECK(macrdna_mlg_munmap(p, 100) == 0);
	CHECK(atomic_load(&dmn.munmaps) == munmaps + 1u);
	CHECK(range_is_free(p, CLIENT_PAGE));
#else
	/* No handler can emulate a BAR access here: the map fails, through libmlg_drm and
	 * directly, and the driver's mapping is handed back instead of committed. */
	errno = 0;
	CHECK(mlg_mmap(NULL, 100, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED);
	CHECK(errno == EOPNOTSUPP);
	CHECK(atomic_load(&dmn.commits) == commits);
	CHECK(atomic_load(&dmn.munmaps) == munmaps + 1u);
	CHECK(atomic_load(&dmn.last_munmap_handle) == atomic_load(&dmn.last_handle));

	errno = 0;
	CHECK(macrdna_mlg_mmap(NULL, 100, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED);
	CHECK(errno == EOPNOTSUPP);
	CHECK(atomic_load(&dmn.commits) == commits);
	CHECK(atomic_load(&dmn.munmaps) == munmaps + 2u);
	CHECK(atomic_load(&dmn.last_munmap_handle) == atomic_load(&dmn.last_handle));
#endif
	atomic_store(&dmn.backing, MACRDNA_RANGE_CPU);
	CHECK(mlg_close(fd) == 0);
	printf("[PASS] bar_window_is_served_only_where_it_can_be_emulated\n");
}

struct stress_arg {
	int fd;
	bool use_ext;
};

static void *mmap_stress_worker(void *varg)
{
	const struct stress_arg *arg = (const struct stress_arg *)varg;
	for (int i = 0; i < 120; i++) {
		const size_t len = (i & 1) ? CLIENT_PAGE : (2u * CLIENT_PAGE);
		uint8_t *p = arg->use_ext ? (uint8_t *)macrdna_mlg_mmap(NULL, len,
		                                                        PROT_READ | PROT_WRITE,
		                                                        MAP_SHARED, arg->fd, 0)
		                          : (uint8_t *)mlg_mmap(NULL, len, PROT_READ | PROT_WRITE,
		                                                MAP_SHARED, arg->fd, 0);
		CHECK(p != (uint8_t *)MAP_FAILED);
		p[0] = (uint8_t)i;
		p[len - 1u] = (uint8_t)(i ^ 0x5Au);
		const int rc = arg->use_ext ? macrdna_mlg_munmap(p, len) : mlg_munmap(p, len);
		CHECK(rc == 0);
	}
	return NULL;
}

static void test_munmap_orders_rpc_before_va_release_and_avoids_ebusy(void)
{
	atomic_store(&dmn.backing, MACRDNA_RANGE_CPU);
	const int fd = mlg_open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	CHECK(fd == DAEMON_FD);

	/* Single-threaded deterministic check: the client VA must still be mapped when the
	 * daemon processes MACRDNA_OP_LX_MUNMAP, so no peer thread can reuse the VA first. */
	atomic_store(&dmn.unmapped_before_rpc, 0u);
	atomic_store(&dmn.check_mapped_on_munmap, true);

	void *p1 = mlg_mmap(NULL, CLIENT_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	CHECK(p1 != MAP_FAILED);
	CHECK(mlg_munmap(p1, CLIENT_PAGE) == 0);
	CHECK(range_is_free(p1, CLIENT_PAGE));

	void *p2 = macrdna_mlg_mmap(NULL, CLIENT_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	CHECK(p2 != MAP_FAILED);
	CHECK(macrdna_mlg_munmap(p2, CLIENT_PAGE) == 0);
	CHECK(range_is_free(p2, CLIENT_PAGE));

	atomic_store(&dmn.check_mapped_on_munmap, false);
	CHECK(atomic_load(&dmn.unmapped_before_rpc) == 0u);

	/* Multi-threaded stress across both mlg_mmap/mlg_munmap and macrdna_mlg_mmap/munmap. */
	atomic_store(&dmn.ebusy_collisions, 0u);
	pthread_t tids[8];
	struct stress_arg args[8];
	for (int i = 0; i < 8; i++) {
		args[i].fd = fd;
		args[i].use_ext = (i >= 4);
		CHECK(pthread_create(&tids[i], NULL, mmap_stress_worker, &args[i]) == 0);
	}
	for (int i = 0; i < 8; i++)
		CHECK(pthread_join(tids[i], NULL) == 0);
	CHECK(atomic_load(&dmn.ebusy_collisions) == 0u);

	CHECK(mlg_close(fd) == 0);
	printf("[PASS] munmap_orders_rpc_before_va_release_and_avoids_ebusy\n");
}

static void test_mlg_munmap_rejects_partial_tracked_unmap(void)
{
	atomic_store(&dmn.backing, MACRDNA_RANGE_CPU);
	const int fd = mlg_open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	CHECK(fd == DAEMON_FD);

	void *p =
		macrdna_mlg_mmap(NULL, 2u * CLIENT_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	CHECK(p != MAP_FAILED);

	const uint32_t munmaps_before = atomic_load(&dmn.munmaps);
	errno = 0;
	CHECK(macrdna_mlg_munmap(p, CLIENT_PAGE) == -1);
	CHECK(errno == EINVAL);
	CHECK(atomic_load(&dmn.munmaps) == munmaps_before);
	/* Both halves of the tracked mapping must remain mapped until full unmap. */
	CHECK(!range_is_free(p, CLIENT_PAGE));
	CHECK(!range_is_free((uint8_t *)p + CLIENT_PAGE, CLIENT_PAGE));

	CHECK(macrdna_mlg_munmap(p, 2u * CLIENT_PAGE) == 0);
	CHECK(atomic_load(&dmn.munmaps) == munmaps_before + 1u);
	CHECK(range_is_free(p, 2u * CLIENT_PAGE));

	/* On 4 KiB-page runtimes (Rosetta 2 x86_64), verify a 4 KiB-aligned leading
	 * padding trim adjacent to a 16 KiB tracked BO succeeds without false EINVAL,
	 * while a 4 KiB-aligned range partially overlapping the tracked BO returns EINVAL. */
	const long hps = sysconf(_SC_PAGESIZE);
	if (hps > 0 && (size_t)hps < CLIENT_PAGE) {
		const size_t hp = (size_t)hps;
		void *res = mmap(NULL, 4u * CLIENT_PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
		CHECK(res != MAP_FAILED);
		uintptr_t base =
			((uintptr_t)res + CLIENT_PAGE - 1u) & ~(uintptr_t)(CLIENT_PAGE - 1u);
		uint8_t *bo_addr = (uint8_t *)(base + CLIENT_PAGE);
		void *bo = macrdna_mlg_mmap(bo_addr, CLIENT_PAGE, PROT_READ | PROT_WRITE,
		                            MAP_SHARED | MAP_FIXED, fd, 0);
		CHECK(bo == bo_addr);

		/* Partial overlap: [base + hp, base + CLIENT_PAGE + hp) overlaps first hp of bo. */
		const uint32_t m_before = atomic_load(&dmn.munmaps);
		errno = 0;
		CHECK(macrdna_mlg_munmap((void *)(base + hp), CLIENT_PAGE) == -1);
		CHECK(errno == EINVAL);
		CHECK(atomic_load(&dmn.munmaps) == m_before);
		CHECK(!range_is_free(bo_addr, CLIENT_PAGE));

		/* Disjoint leading trim ending exactly at bo_addr: [base + hp, base + CLIENT_PAGE). */
		CHECK(macrdna_mlg_munmap((void *)(base + hp), CLIENT_PAGE - hp) == 0);
		CHECK(atomic_load(&dmn.munmaps) == m_before);
		CHECK(!range_is_free(bo_addr, CLIENT_PAGE));

		CHECK(macrdna_mlg_munmap(bo_addr, CLIENT_PAGE) == 0);
		CHECK(atomic_load(&dmn.munmaps) == m_before + 1u);
		(void)munmap(res, 4u * CLIENT_PAGE);
	}

	CHECK(mlg_close(fd) == 0);
	printf("[PASS] mlg_munmap_rejects_partial_tracked_unmap\n");
}

static void *blocking_wait_worker(void *arg)
{
	int fd = *(int *)arg;
	uint32_t handle = 1u;
	struct drm_syncobj_wait w = {
		.handles = (uint64_t)(uintptr_t)&handle,
		.timeout_nsec = INT64_MAX,
		.count_handles = 1u,
		.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL,
	};
	CHECK(mlg_ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &w) == 0);
	return NULL;
}

static void test_non_sleeping_ioctl_bypasses_async_slot_gate(void)
{
	const int fd = mlg_open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	CHECK(fd == DAEMON_FD);

	atomic_store(&dmn.held_async_count, 0u);
	atomic_store(&dmn.sync_ioctl_count, 0u);
	atomic_store(&dmn.hold_async_ioctls, true);

	pthread_attr_t attr;
	CHECK(pthread_attr_init(&attr) == 0);
	CHECK(pthread_attr_setstacksize(&attr, 256u * 1024u) == 0);

	pthread_t tids[MLG_LX_MAX_ASYNC];
	int fd_arg = fd;
	for (unsigned i = 0; i < MLG_LX_MAX_ASYNC; i++)
		CHECK(pthread_create(&tids[i], &attr, blocking_wait_worker, &fd_arg) == 0);
	(void)pthread_attr_destroy(&attr);

	/* Wait until all MLG_LX_MAX_ASYNC slots are saturated at the daemon. */
	for (int i = 0; i < 5000 && atomic_load(&dmn.held_async_count) < MLG_LX_MAX_ASYNC; i++)
		usleep(1000);
	CHECK(atomic_load(&dmn.held_async_count) == MLG_LX_MAX_ASYNC);

	/* A non-sleeping SYNCOBJ_SIGNAL (async == 0) must bypass the async slot gate
	 * and unblock the saturated waiters instead of deadlocking. */
	alarm(3);
	uint32_t handle = 1u;
	struct drm_syncobj_array sig = {
		.handles = (uint64_t)(uintptr_t)&handle,
		.count_handles = 1u,
	};
	CHECK(mlg_ioctl(fd, DRM_IOCTL_SYNCOBJ_SIGNAL, &sig) == 0);
	alarm(0);

	CHECK(atomic_load(&dmn.sync_ioctl_count) == 1u);
	for (unsigned i = 0; i < MLG_LX_MAX_ASYNC; i++)
		CHECK(pthread_join(tids[i], NULL) == 0);

	atomic_store(&dmn.hold_async_ioctls, false);
	CHECK(mlg_close(fd) == 0);
	printf("[PASS] non_sleeping_ioctl_bypasses_async_slot_gate\n");
}

typedef void (*test_fn)(void);

int main(void)
{
	dmn_start();

	static const test_fn tests[] = {
		test_mlg_mmap_sends_whole_client_pages,
		test_unplaced_mappings_are_client_page_aligned,
		test_placed_mappings_take_whole_client_pages,
		test_bar_window_is_served_only_where_it_can_be_emulated,
		test_munmap_orders_rpc_before_va_release_and_avoids_ebusy,
		test_mlg_munmap_rejects_partial_tracked_unmap,
		test_non_sleeping_ioctl_bypasses_async_slot_gate,
	};
	const size_t count = sizeof(tests) / sizeof(tests[0]);
	for (size_t i = 0; i < count; i++)
		tests[i]();
	printf("ALL MACRDNA CLIENT MMAP SUITES PASSED (%zu/%zu)\n", count, count);
	return 0;
}
