/*
 * macrdna Stage 1b: macrdna_wire.c
 *
 * Plain-C11 implementation of the deepened macrdna Wire v2 module:
 *   - SOCK_STREAM + SCM_RIGHTS exact framing (header-attached fds, MSG_CTRUNC, FD_CLOEXEC)
 *   - Uniform Wire v2 Slab Bundle prefix encoding & opcode-agnostic client fd caching
 *   - Inline-16 auto-spilling contiguous extent coalescer
 *   - Scoped daemon peer loop with structural two-phase teardown
 *   - Multiplexed (background reader) & sync-only client RPC engine
 *   - Pre-validated MAP_SHARED | MAP_FIXED slab extent stitching with UNMAP / RESTORE_NONE rollback
 *   - 16 KiB-aligned address space for unplaced mappings, also under Rosetta 2's 4 KiB pages
 *   - Bidirectional Darwin <-> Linux asm-generic errno translation & INT32_MIN-safe formatting
 */

#include "macrdna_wire.h"
#include "macrdna_client_page.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define MACRDNA_SCRATCH_RETAIN_MAX (256u * 1024u)
#define MACRDNA_DEFAULT_SOCK_BUF   (4u << 20)
#define MACRDNA_RECV_CMSG_MAX_FDS  64u

/* ------------------------------------------------------------------------- */
/* Bidirectional Darwin <-> Linux asm-generic errno translation              */
/* ------------------------------------------------------------------------- */

struct errno_entry {
	int         host_err;
	int         lx_err;
	const char *msg;
};

static const struct errno_entry k_errno_table[] = {
	{ EPERM,        MACRDNA_LX_EPERM,        "Operation not permitted" },
	{ ENOENT,       MACRDNA_LX_ENOENT,       "No such file or directory" },
	{ ESRCH,        MACRDNA_LX_ESRCH,        "No such process" },
	{ EINTR,        MACRDNA_LX_EINTR,        "Interrupted system call" },
	{ EIO,          MACRDNA_LX_EIO,          "Input/output error" },
	{ ENXIO,        MACRDNA_LX_ENXIO,        "No such device or address" },
	{ E2BIG,        MACRDNA_LX_E2BIG,        "Argument list too long" },
	{ ENOEXEC,      MACRDNA_LX_ENOEXEC,      "Exec format error" },
	{ EBADF,        MACRDNA_LX_EBADF,        "Bad file descriptor" },
	{ ECHILD,       MACRDNA_LX_ECHILD,       "No child processes" },
	{ EAGAIN,       MACRDNA_LX_EAGAIN,       "Resource temporarily unavailable" },
	{ ENOMEM,       MACRDNA_LX_ENOMEM,       "Cannot allocate memory" },
	{ EACCES,       MACRDNA_LX_EACCES,       "Permission denied" },
	{ EFAULT,       MACRDNA_LX_EFAULT,       "Bad address" },
	{ EBUSY,        MACRDNA_LX_EBUSY,        "Device or resource busy" },
	{ EEXIST,       MACRDNA_LX_EEXIST,       "File exists" },
	{ EXDEV,        MACRDNA_LX_EXDEV,        "Invalid cross-device link" },
	{ ENODEV,       MACRDNA_LX_ENODEV,       "No such device" },
	{ ENOTDIR,      MACRDNA_LX_ENOTDIR,      "Not a directory" },
	{ EISDIR,       MACRDNA_LX_EISDIR,       "Is a directory" },
	{ EINVAL,       MACRDNA_LX_EINVAL,       "Invalid argument" },
	{ ENFILE,       MACRDNA_LX_ENFILE,       "Too many open files in system" },
	{ EMFILE,       MACRDNA_LX_EMFILE,       "Too many open files" },
	{ ENOTTY,       MACRDNA_LX_ENOTTY,       "Inappropriate ioctl for device" },
	{ EFBIG,        MACRDNA_LX_EFBIG,        "File too large" },
	{ ENOSPC,       MACRDNA_LX_ENOSPC,       "No space left on device" },
	{ ESPIPE,       MACRDNA_LX_ESPIPE,       "Illegal seek" },
	{ EROFS,        MACRDNA_LX_EROFS,        "Read-only file system" },
	{ EMLINK,       MACRDNA_LX_EMLINK,       "Too many links" },
	{ EPIPE,        MACRDNA_LX_EPIPE,        "Broken pipe" },
	{ EDOM,         MACRDNA_LX_EDOM,         "Numerical argument out of domain" },
	{ ERANGE,       MACRDNA_LX_ERANGE,       "Numerical result out of range" },
	{ EDEADLK,      MACRDNA_LX_EDEADLK,      "Resource deadlock avoided" },
	{ ENAMETOOLONG, MACRDNA_LX_ENAMETOOLONG, "File name too long" },
	{ ENOSYS,       MACRDNA_LX_ENOSYS,       "Function not implemented" },
#ifdef ETIME
	{ ETIME,        MACRDNA_LX_ETIME,        "Timer expired" },
#else
	{ -1,           MACRDNA_LX_ETIME,        "Timer expired" },
#endif
	{ EPROTO,       MACRDNA_LX_EPROTO,       "Protocol error" },
	{ EOVERFLOW,    MACRDNA_LX_EOVERFLOW,    "Value too large for defined data type" },
	{ ENOTSOCK,     MACRDNA_LX_ENOTSOCK,     "Socket operation on non-socket" },
	{ EMSGSIZE,     MACRDNA_LX_EMSGSIZE,     "Message too long" },
	{ EOPNOTSUPP,   MACRDNA_LX_EOPNOTSUPP,   "Operation not supported" },
#if defined(ENOTSUP) && (ENOTSUP != EOPNOTSUPP)
	{ ENOTSUP,      MACRDNA_LX_EOPNOTSUPP,   "Operation not supported" },
#endif
	{ ECONNABORTED, MACRDNA_LX_ECONNABORTED, "Software caused connection abort" },
	{ ECONNRESET,   MACRDNA_LX_ECONNRESET,   "Connection reset by peer" },
	{ ENOBUFS,      MACRDNA_LX_ENOBUFS,      "No buffer space available" },
	{ ESHUTDOWN,    MACRDNA_LX_ESHUTDOWN,    "Cannot send after transport endpoint shutdown" },
	{ ETIMEDOUT,    MACRDNA_LX_ETIMEDOUT,    "Connection timed out" },
	{ ECONNREFUSED, MACRDNA_LX_ECONNREFUSED, "Connection refused" },
	{ EALREADY,     MACRDNA_LX_EALREADY,     "Operation already in progress" },
	{ EINPROGRESS,  MACRDNA_LX_EINPROGRESS,  "Operation now in progress" },
	{ EDQUOT,       MACRDNA_LX_EDQUOT,       "Disk quota exceeded" },
	{ ECANCELED,    MACRDNA_LX_ECANCELED,    "Operation canceled" },
};

int32_t macrdna_wire_errno(int32_t err, enum macrdna_errno_dir dir)
{
	if (err == 0)
		return 0;

	bool neg = (err < 0);
	uint32_t mag = neg ? ((uint32_t)(-(err + 1)) + 1u) : (uint32_t)err;
	int mapped = (dir == MACRDNA_ERRNO_HOST_TO_WIRE) ? MACRDNA_LX_EIO : EIO;

	for (size_t i = 0; i < sizeof(k_errno_table) / sizeof(k_errno_table[0]); i++) {
		if (k_errno_table[i].host_err <= 0)
			continue;
		if (dir == MACRDNA_ERRNO_HOST_TO_WIRE) {
			if ((uint32_t)k_errno_table[i].host_err == mag) {
				mapped = k_errno_table[i].lx_err;
				break;
			}
		} else {
			if ((uint32_t)k_errno_table[i].lx_err == mag) {
				mapped = k_errno_table[i].host_err;
				break;
			}
		}
	}

	return neg ? -(int32_t)mapped : (int32_t)mapped;
}

static int32_t wire_err_from_sys(int host_errno, bool has_timeout)
{
	if (host_errno == 0)
		return -MACRDNA_LX_EIO;
	if (has_timeout && (host_errno == EAGAIN || host_errno == EWOULDBLOCK))
		return -MACRDNA_LX_ETIMEDOUT;
	return macrdna_wire_errno(-host_errno, MACRDNA_ERRNO_HOST_TO_WIRE);
}

const char *macrdna_wire_strerror(int32_t wire_status, char *buf, size_t bufsz)
{
	if (!buf || bufsz == 0)
		return "unknown error";
	if (wire_status == 0) {
		snprintf(buf, bufsz, "ok");
		return buf;
	}
	if (wire_status > 0) {
		snprintf(buf, bufsz, "wire protocol error (%d)", (int)wire_status);
		return buf;
	}

	uint32_t lx_err = (uint32_t)(-(wire_status + 1)) + 1u;
	const char *msg = NULL;
	for (size_t i = 0; i < sizeof(k_errno_table) / sizeof(k_errno_table[0]); i++) {
		if ((uint32_t)k_errno_table[i].lx_err == lx_err) {
			msg = k_errno_table[i].msg;
			break;
		}
	}
	if (msg)
		snprintf(buf, bufsz, "%s", msg);
	else
		snprintf(buf, bufsz, "daemon error %d", (int)wire_status);
	return buf;
}

/* ------------------------------------------------------------------------- */
/* Inline-16 auto-spilling contiguous extent coalescer                       */
/* ------------------------------------------------------------------------- */

void macrdna_extents_init(struct macrdna_extents *ext, const struct macrdna_slab_ops *slab_ops)
{
	if (!ext)
		return;
	ext->items     = ext->inline_buf_;
	ext->count     = 0;
	ext->slab_mask = 0;
	ext->err       = 0;
	ext->cap_      = MACRDNA_EXTENTS_INLINE_CAP;
	ext->slab_ops_ = slab_ops;
}

int32_t macrdna_extents_add(struct macrdna_extents *ext, uint32_t backing, uint32_t bar,
			   uint64_t addr_or_off, uint64_t bytes)
{
	if (!ext)
		return -MACRDNA_LX_EINVAL;
	if (ext->cap_ == 0 || !ext->items) {
		ext->err = -MACRDNA_LX_EINVAL;
		return ext->err;
	}
	if (ext->err != 0)
		return ext->err;
	if (bytes == 0)
		return 0;

	struct macrdna_mmap_extent cur = {0};
	cur.backing = backing;
	cur.bytes   = bytes;

	if (backing == MACRDNA_RANGE_CPU) {
		if (!ext->slab_ops_ || !ext->slab_ops_->va_to_slab) {
			ext->err = -MACRDNA_LX_EFAULT;
			return ext->err;
		}
		uint32_t slab_id = 0;
		uint64_t slab_off = 0, slab_rem = 0;
		if (ext->slab_ops_->va_to_slab(ext->slab_ops_->ctx,
					       (const void *)(uintptr_t)addr_or_off,
					       &slab_id, &slab_off, &slab_rem) != 0 ||
		    bytes > slab_rem || slab_id >= MACRDNA_MAX_WIRE_SLABS) {
			ext->err = -MACRDNA_LX_EFAULT;
			return ext->err;
		}
		cur.slab_or_bar = slab_id;
		cur.offset      = slab_off;
		ext->slab_mask |= (1u << slab_id);
	} else if (backing == MACRDNA_RANGE_BAR) {
		cur.slab_or_bar = bar;
		cur.offset      = addr_or_off;
	} else {
		ext->err = -MACRDNA_LX_EINVAL;
		return ext->err;
	}

	/* Coalesce before checking capacity to avoid false -E2BIG on final contiguous run */
	if (ext->count > 0) {
		struct macrdna_mmap_extent *prev = &ext->items[ext->count - 1];
		if (prev->backing == cur.backing &&
		    prev->slab_or_bar == cur.slab_or_bar &&
		    prev->offset <= UINT64_MAX - prev->bytes &&
		    prev->offset + prev->bytes == cur.offset &&
		    prev->bytes <= UINT64_MAX - cur.bytes) {
			prev->bytes += cur.bytes;
			return 0;
		}
	}

	if (ext->count >= MACRDNA_MAX_MMAP_EXTENTS) {
		ext->err = -MACRDNA_LX_E2BIG;
		return ext->err;
	}

	if (ext->count == ext->cap_) {
		uint32_t new_cap = ext->cap_ * 2u;
		if (new_cap < ext->cap_ || new_cap > MACRDNA_MAX_MMAP_EXTENTS)
			new_cap = MACRDNA_MAX_MMAP_EXTENTS;

		struct macrdna_mmap_extent *next_items = NULL;
		if (ext->items == ext->inline_buf_) {
			next_items = (struct macrdna_mmap_extent *)malloc(
				(size_t)new_cap * sizeof(*next_items));
			if (next_items) {
				memcpy(next_items, ext->inline_buf_,
				       (size_t)ext->count * sizeof(*next_items));
			}
		} else {
			next_items = (struct macrdna_mmap_extent *)realloc(
				ext->items, (size_t)new_cap * sizeof(*next_items));
		}
		if (!next_items) {
			ext->err = -MACRDNA_LX_ENOMEM;
			return ext->err;
		}
		ext->items = next_items;
		ext->cap_  = new_cap;
	}

	ext->items[ext->count++] = cur;
	return 0;
}

void macrdna_extents_destroy(struct macrdna_extents *ext)
{
	if (!ext)
		return;
	if (ext->items && ext->items != ext->inline_buf_)
		free(ext->items);
	ext->items = ext->inline_buf_;
	ext->count = 0;
	ext->cap_  = MACRDNA_EXTENTS_INLINE_CAP;
}

/* ------------------------------------------------------------------------- */
/* Internal SOCK_STREAM + SCM_RIGHTS framing helpers                         */
/* ------------------------------------------------------------------------- */

static void configure_socket(int fd, uint32_t sock_buf_bytes, uint32_t timeout_ms,
			     bool apply_rcvtimeo)
{
	(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
	int one = 1;
	(void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
	if (sock_buf_bytes > 0) {
		int bs = (int)sock_buf_bytes;
		(void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &bs, sizeof(bs));
		(void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bs, sizeof(bs));
	}
	if (timeout_ms > 0) {
		struct timeval tv;
		tv.tv_sec  = (time_t)(timeout_ms / 1000u);
		tv.tv_usec = (suseconds_t)((timeout_ms % 1000u) * 1000u);
		if (apply_rcvtimeo)
			(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	}
}

static int32_t send_all(int fd, const void *buf, size_t len, bool has_timeout)
{
	const uint8_t *p = (const uint8_t *)buf;
	while (len > 0) {
		ssize_t n = send(fd, p, len, 0);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return wire_err_from_sys(errno, has_timeout);
		}
		if (n == 0)
			return -MACRDNA_LX_ECONNRESET;
		p   += (size_t)n;
		len -= (size_t)n;
	}
	return 0;
}

static int32_t send_iov_all(int fd, struct iovec *iov, int iovcnt, bool has_timeout)
{
	int idx = 0;
	while (idx < iovcnt) {
		if (iov[idx].iov_len == 0) {
			idx++;
			continue;
		}
		struct msghdr msg;
		memset(&msg, 0, sizeof(msg));
		msg.msg_iov    = &iov[idx];
		msg.msg_iovlen = iovcnt - idx;

		ssize_t n = sendmsg(fd, &msg, 0);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return wire_err_from_sys(errno, has_timeout);
		}
		if (n == 0)
			return -MACRDNA_LX_ECONNRESET;

		size_t rem = (size_t)n;
		while (idx < iovcnt && rem > 0) {
			if (rem < iov[idx].iov_len) {
				iov[idx].iov_base = (uint8_t *)iov[idx].iov_base + rem;
				iov[idx].iov_len -= rem;
				rem = 0;
			} else {
				rem -= iov[idx].iov_len;
				idx++;
			}
		}
	}
	return 0;
}

static int32_t send_hdr_with_fds(int fd, const struct macrdna_msg_hdr *hdr,
				 const int *fds, unsigned int nfds, bool has_timeout)
{
	if (nfds == 0)
		return send_all(fd, hdr, sizeof(*hdr), has_timeout);
	if (nfds > MACRDNA_MAX_WIRE_SLABS)
		return -MACRDNA_LX_EINVAL;

	struct iovec iov = {
		.iov_base = (void *)hdr,
		.iov_len  = sizeof(*hdr),
	};
	union {
		struct cmsghdr align;
		uint8_t        buf[CMSG_SPACE(sizeof(int) * MACRDNA_MAX_WIRE_SLABS)];
	} cbuf;
	memset(&cbuf, 0, sizeof(cbuf));

	struct msghdr msg;
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov        = &iov;
	msg.msg_iovlen     = 1;
	msg.msg_control    = cbuf.buf;
	msg.msg_controllen = (socklen_t)CMSG_SPACE(sizeof(int) * nfds);

	struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
	cm->cmsg_level = SOL_SOCKET;
	cm->cmsg_type  = SCM_RIGHTS;
	cm->cmsg_len   = (socklen_t)CMSG_LEN(sizeof(int) * nfds);
	memcpy(CMSG_DATA(cm), fds, sizeof(int) * nfds);

	size_t sent = 0;
	while (sent < sizeof(*hdr)) {
		ssize_t n;
		if (sent == 0) {
			n = sendmsg(fd, &msg, 0);
		} else {
			n = send(fd, (const uint8_t *)hdr + sent, sizeof(*hdr) - sent, 0);
		}
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return wire_err_from_sys(errno, has_timeout);
		}
		if (n == 0)
			return -MACRDNA_LX_ECONNRESET;
		sent += (size_t)n;
	}
	return 0;
}

struct recv_wait_ctx {
	int      wake_rd;
	bool     has_timeout;
	uint64_t deadline_ns;
};

static uint64_t monotonic_now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int create_wake_pipe(int pfd[2])
{
	pfd[0] = -1;
	pfd[1] = -1;
	if (pipe(pfd) != 0)
		return -1;
	for (int i = 0; i < 2; i++) {
		(void)fcntl(pfd[i], F_SETFD, FD_CLOEXEC);
		int fl = fcntl(pfd[i], F_GETFL, 0);
		if (fl >= 0)
			(void)fcntl(pfd[i], F_SETFL, fl | O_NONBLOCK);
	}
	return 0;
}

static void signal_wake_fd(int wake_wr)
{
	if (wake_wr < 0)
		return;
	uint8_t b = 1u;
	ssize_t n;
	do {
		n = write(wake_wr, &b, 1u);
	} while (n < 0 && errno == EINTR);
	(void)n;
}

/*
 * Wait for fd readability or an explicit shutdown/close wake pipe signal.
 * Combined with MSG_DONTWAIT on recv()/recvmsg(), this prevents blocking inside
 * kernel soreceive() where Darwin/XNU shutdown(SHUT_RDWR) on AF_UNIX sockets
 * can lose a concurrent wakeup while the peer fd remains open.
 */
static int32_t wait_readable_or_wake(int fd, const struct recv_wait_ctx *rctx)
{
	struct pollfd pfds[2] = {
		{ .fd = fd,            .events = POLLIN, .revents = 0 },
		{ .fd = rctx->wake_rd, .events = POLLIN, .revents = 0 },
	};
	for (;;) {
		int poll_ms = -1;
		if (rctx->has_timeout) {
			uint64_t now_ns = monotonic_now_ns();
			if (now_ns >= rctx->deadline_ns)
				return -MACRDNA_LX_ETIMEDOUT;
			uint64_t rem_ms = (rctx->deadline_ns - now_ns + 999999ULL) / 1000000ULL;
			if (rem_ms > (uint64_t)INT_MAX)
				rem_ms = (uint64_t)INT_MAX;
			poll_ms = (int)rem_ms;
		}
		pfds[0].revents = 0;
		pfds[1].revents = 0;
		int pr = poll(pfds, 2, poll_ms);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			return wire_err_from_sys(errno, rctx->has_timeout);
		}
		if (pr == 0)
			return -MACRDNA_LX_ETIMEDOUT;
		if (pfds[1].revents != 0)
			return -MACRDNA_LX_ECONNRESET;
		if (pfds[0].revents & POLLNVAL)
			return -MACRDNA_LX_EBADF;
		return 0;
	}
}

static int32_t recv_all(int fd, void *buf, size_t len, const struct recv_wait_ctx *rctx)
{
	uint8_t *p = (uint8_t *)buf;
	bool use_wake = (rctx && rctx->wake_rd >= 0);
	bool has_timeout = (rctx && rctx->has_timeout);
	int rflags = use_wake ? MSG_DONTWAIT : 0;
	while (len > 0) {
		ssize_t n = recv(fd, p, len, rflags);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (use_wake && (errno == EAGAIN || errno == EWOULDBLOCK)) {
				int32_t wrc = wait_readable_or_wake(fd, rctx);
				if (wrc != 0)
					return wrc;
				continue;
			}
			return wire_err_from_sys(errno, has_timeout);
		}
		if (n == 0)
			return -MACRDNA_LX_ECONNRESET;
		p   += (size_t)n;
		len -= (size_t)n;
	}
	return 0;
}

static int32_t recv_discard(int fd, size_t len, const struct recv_wait_ctx *rctx)
{
	uint8_t sink[4096];
	while (len > 0) {
		size_t chunk = (len < sizeof(sink)) ? len : sizeof(sink);
		int32_t rc = recv_all(fd, sink, chunk, rctx);
		if (rc != 0)
			return rc;
		len -= chunk;
	}
	return 0;
}

static void close_fd_array(int *fds, unsigned int nfds)
{
	if (!fds)
		return;
	for (unsigned int i = 0; i < nfds; i++) {
		if (fds[i] >= 0) {
			close(fds[i]);
			fds[i] = -1;
		}
	}
}

static int32_t recv_hdr_with_fds(int fd, struct macrdna_msg_hdr *hdr,
				 int *fds, unsigned int max_fds,
				 unsigned int *nfds_out,
				 const struct recv_wait_ctx *rctx)
{
	uint8_t *dst = (uint8_t *)hdr;
	size_t got = 0;
	unsigned int fcount = 0;
	bool proto_err = false;
	bool use_wake = (rctx && rctx->wake_rd >= 0);
	bool has_timeout = (rctx && rctx->has_timeout);
	int rflags = use_wake ? MSG_DONTWAIT : 0;

	while (got < sizeof(*hdr)) {
		struct iovec iov = {
			.iov_base = dst + got,
			.iov_len  = sizeof(*hdr) - got,
		};
		union {
			struct cmsghdr align;
			uint8_t        buf[CMSG_SPACE(sizeof(int) * MACRDNA_RECV_CMSG_MAX_FDS)];
		} cbuf;
		memset(&cbuf, 0, sizeof(cbuf));
		struct msghdr msg;
		memset(&msg, 0, sizeof(msg));
		msg.msg_iov        = &iov;
		msg.msg_iovlen     = 1;
		msg.msg_control    = cbuf.buf;
		msg.msg_controllen = sizeof(cbuf.buf);

		ssize_t n = recvmsg(fd, &msg, rflags);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (use_wake && (errno == EAGAIN || errno == EWOULDBLOCK)) {
				int32_t wrc = wait_readable_or_wake(fd, rctx);
				if (wrc != 0) {
					close_fd_array(fds, fcount);
					return wrc;
				}
				continue;
			}
			int err = errno;
			close_fd_array(fds, fcount);
			return wire_err_from_sys(err, has_timeout);
		}
		if (n == 0) {
			close_fd_array(fds, fcount);
			return -MACRDNA_LX_ECONNRESET;
		}
		got += (size_t)n;

		if (msg.msg_flags & MSG_CTRUNC)
			proto_err = true;

		/*
		 * Clamp cm->cmsg_len to msg_controllen: on Darwin/XNU, MSG_CTRUNC
		 * leaves cm->cmsg_len at the untruncated sender length even though
		 * msg_controllen stops at sizeof(cbuf.buf).
		 */
		const uint8_t *ctrl_end = (const uint8_t *)msg.msg_control + msg.msg_controllen;
		for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
			const uint8_t *cm_base = (const uint8_t *)cm;
			if (cm_base + CMSG_LEN(0) > ctrl_end || cm->cmsg_len < CMSG_LEN(0)) {
				proto_err = true;
				break;
			}
			if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
				const uint8_t *data = (const uint8_t *)CMSG_DATA(cm);
				size_t max_avail = (size_t)(ctrl_end - data);
				size_t claimed = (size_t)(cm->cmsg_len - CMSG_LEN(0));
				if (claimed > max_avail)
					proto_err = true;
				size_t bytes = (claimed < max_avail) ? claimed : max_avail;
				size_t count = bytes / sizeof(int);
				for (size_t i = 0; i < count; i++) {
					int rfd = -1;
					memcpy(&rfd, data + i * sizeof(int), sizeof(int));
					if (fds && fcount < max_fds && !proto_err) {
						(void)fcntl(rfd, F_SETFD, FD_CLOEXEC);
						fds[fcount++] = rfd;
					} else {
						close(rfd);
						proto_err = true;
					}
				}
				if (claimed > max_avail)
					break;
			}
		}
		if (proto_err)
			break;
	}

	if (proto_err) {
		close_fd_array(fds, fcount);
		return -MACRDNA_LX_EPROTO;
	}
	if (nfds_out)
		*nfds_out = fcount;
	return 0;
}

/* ------------------------------------------------------------------------- */
/* Daemon Peer Seam                                                          */
/* ------------------------------------------------------------------------- */

struct macrdna_peer {
	atomic_int                    fd;
	int                           wake_rd;
	atomic_int                    wake_wr;
	const struct macrdna_slab_ops *slab_ops;
	pthread_mutex_t               write_lock;
	uint32_t                      sent_slabs_mask;
	atomic_bool                   closed;
};

int32_t macrdna_peer_serve(int fd,
			  const struct macrdna_slab_ops *slab_ops,
			  const struct macrdna_peer_callbacks *cb,
			  void *user_ctx)
{
	if (fd < 0 || !cb || !cb->on_request) {
		if (fd >= 0)
			close(fd);
		return -MACRDNA_LX_EINVAL;
	}

	int wp[2];
	if (create_wake_pipe(wp) != 0) {
		int err = errno;
		close(fd);
		return wire_err_from_sys(err, false);
	}

	configure_socket(fd, MACRDNA_DEFAULT_SOCK_BUF, 0, false);

	struct macrdna_peer peer;
	memset(&peer, 0, sizeof(peer));
	atomic_init(&peer.fd, fd);
	peer.wake_rd = wp[0];
	atomic_init(&peer.wake_wr, wp[1]);
	peer.slab_ops = slab_ops;
	pthread_mutex_init(&peer.write_lock, NULL);
	atomic_store(&peer.closed, false);

	if (cb->on_open)
		cb->on_open(&peer, user_ctx);

	struct recv_wait_ctx rctx = {
		.wake_rd     = peer.wake_rd,
		.has_timeout = false,
		.deadline_ns = 0,
	};
	uint8_t *scratch = NULL;
	size_t scratch_cap = 0;
	int32_t exit_reason = 0;

	for (;;) {
		if (atomic_load_explicit(&peer.closed, memory_order_acquire)) {
			exit_reason = -MACRDNA_LX_ECONNRESET;
			break;
		}
		struct macrdna_msg_hdr hdr;
		/* Client requests never carry SCM_RIGHTS; recv_hdr_with_fds closes any stray fds */
		int32_t rc = recv_hdr_with_fds(fd, &hdr, NULL, 0, NULL, &rctx);
		if (rc != 0) {
			exit_reason = rc;
			break;
		}
		if (hdr.magic != MACRDNA_WIRE_MAGIC ||
		    hdr.version != MACRDNA_WIRE_VERSION ||
		    hdr.payload_len > MACRDNA_MAX_PAYLOAD_BYTES) {
			exit_reason = -MACRDNA_LX_EPROTO;
			break;
		}

		const uint8_t *payload = NULL;
		if (hdr.payload_len > 0) {
			if (hdr.payload_len > scratch_cap) {
				uint8_t *next = (uint8_t *)realloc(scratch, hdr.payload_len);
				if (!next) {
					exit_reason = -MACRDNA_LX_ENOMEM;
					break;
				}
				scratch = next;
				scratch_cap = hdr.payload_len;
			}
			rc = recv_all(fd, scratch, hdr.payload_len, &rctx);
			if (rc != 0) {
				exit_reason = rc;
				break;
			}
			payload = scratch;
		}

		cb->on_request(&peer, &hdr, payload, user_ctx);

		if (scratch_cap > MACRDNA_SCRATCH_RETAIN_MAX) {
			free(scratch);
			scratch = NULL;
			scratch_cap = 0;
		}
	}

	/* Phase 1: mark closed and wake any blocked I/O before joining async workers */
	atomic_store_explicit(&peer.closed, true, memory_order_release);
	signal_wake_fd(atomic_load_explicit(&peer.wake_wr, memory_order_acquire));
	(void)shutdown(fd, SHUT_RDWR);

	if (cb->on_disconnect)
		cb->on_disconnect(&peer, exit_reason, user_ctx);

	/* Phase 2: all async workers have joined; safe to close fds and destroy mutex */
	pthread_mutex_lock(&peer.write_lock);
	int close_fd = atomic_exchange_explicit(&peer.fd, -1, memory_order_acq_rel);
	if (close_fd >= 0)
		close(close_fd);
	int close_wfd = atomic_exchange_explicit(&peer.wake_wr, -1, memory_order_acq_rel);
	if (close_wfd >= 0)
		close(close_wfd);
	if (peer.wake_rd >= 0) {
		close(peer.wake_rd);
		peer.wake_rd = -1;
	}
	pthread_mutex_unlock(&peer.write_lock);
	pthread_mutex_destroy(&peer.write_lock);
	free(scratch);

	return (exit_reason == -MACRDNA_LX_ECONNRESET) ? 0 : exit_reason;
}

int32_t macrdna_peer_reply(struct macrdna_peer *peer, const struct macrdna_reply_spec *spec)
{
	if (!peer || !spec)
		return -MACRDNA_LX_EINVAL;
	if ((spec->part0_len > 0 && !spec->part0) ||
	    (spec->part1_len > 0 && !spec->part1))
		return -MACRDNA_LX_EINVAL;
#if MACRDNA_MAX_WIRE_SLABS < 32
	if ((spec->slab_mask >> MACRDNA_MAX_WIRE_SLABS) != 0)
		return -MACRDNA_LX_EINVAL;
#endif

	pthread_mutex_lock(&peer->write_lock);
	int fd = atomic_load_explicit(&peer->fd, memory_order_acquire);
	if (atomic_load_explicit(&peer->closed, memory_order_acquire) || fd < 0) {
		pthread_mutex_unlock(&peer->write_lock);
		return -MACRDNA_LX_ECONNRESET;
	}

	uint32_t new_mask = (spec->status == 0) ? (spec->slab_mask & ~peer->sent_slabs_mask) : 0u;
	struct macrdna_slab_desc slab_descs[MACRDNA_MAX_WIRE_SLABS];
	int slab_fds[MACRDNA_MAX_WIRE_SLABS];
	unsigned int nslabs = 0;

	if (new_mask != 0) {
		if (!peer->slab_ops || !peer->slab_ops->slab_fd) {
			pthread_mutex_unlock(&peer->write_lock);
			return -MACRDNA_LX_EFAULT;
		}
		for (uint32_t s = 0; s < MACRDNA_MAX_WIRE_SLABS; s++) {
			if (!(new_mask & (1u << s)))
				continue;
			size_t ssz = 0;
			int sfd = peer->slab_ops->slab_fd(peer->slab_ops->ctx, s, &ssz);
			if (sfd < 0 || ssz == 0) {
				pthread_mutex_unlock(&peer->write_lock);
				return -MACRDNA_LX_EFAULT;
			}
			slab_descs[nslabs].slab_id   = s;
			slab_descs[nslabs].reserved  = 0;
			slab_descs[nslabs].slab_size = (uint64_t)ssz;
			slab_fds[nslabs]             = sfd;
			nslabs++;
		}
	}

	struct macrdna_slab_bundle_hdr bundle_hdr = {
		.nslab_fds = nslabs,
		.reserved  = 0,
	};
	uint64_t bundle_bytes = (nslabs > 0)
		? (sizeof(bundle_hdr) + (uint64_t)nslabs * sizeof(struct macrdna_slab_desc))
		: 0u;
	uint64_t total_payload = bundle_bytes + (uint64_t)spec->part0_len + (uint64_t)spec->part1_len;
	if (total_payload > MACRDNA_MAX_PAYLOAD_BYTES) {
		pthread_mutex_unlock(&peer->write_lock);
		return -MACRDNA_LX_E2BIG;
	}

	struct macrdna_msg_hdr hdr = {
		.magic       = MACRDNA_WIRE_MAGIC,
		.version     = MACRDNA_WIRE_VERSION,
		.op          = spec->op,
		.flags       = (spec->flags & ~MACRDNA_FLAG_HAS_SLAB_FDS) |
			       (nslabs > 0 ? MACRDNA_FLAG_HAS_SLAB_FDS : 0u),
		.req_id      = spec->req_id,
		.payload_len = (uint32_t)total_payload,
		.status      = spec->status,
	};

	int32_t rc = send_hdr_with_fds(fd, &hdr, slab_fds, nslabs, false);
	if (rc == 0 && total_payload > 0) {
		struct iovec iov[4];
		int iovcnt = 0;
		if (nslabs > 0) {
			iov[iovcnt].iov_base = &bundle_hdr;
			iov[iovcnt].iov_len  = sizeof(bundle_hdr);
			iovcnt++;
			iov[iovcnt].iov_base = slab_descs;
			iov[iovcnt].iov_len  = (size_t)nslabs * sizeof(struct macrdna_slab_desc);
			iovcnt++;
		}
		if (spec->part0_len > 0) {
			iov[iovcnt].iov_base = (void *)spec->part0;
			iov[iovcnt].iov_len  = spec->part0_len;
			iovcnt++;
		}
		if (spec->part1_len > 0) {
			iov[iovcnt].iov_base = (void *)spec->part1;
			iov[iovcnt].iov_len  = spec->part1_len;
			iovcnt++;
		}
		rc = send_iov_all(fd, iov, iovcnt, false);
	}

	if (rc == 0) {
		peer->sent_slabs_mask |= new_mask;
	} else {
		/* Transport failed mid-frame; close stream so no corrupt trailing bytes follow */
		atomic_store_explicit(&peer->closed, true, memory_order_release);
		signal_wake_fd(atomic_load_explicit(&peer->wake_wr, memory_order_acquire));
		(void)shutdown(fd, SHUT_RDWR);
	}

	pthread_mutex_unlock(&peer->write_lock);
	return rc;
}

int32_t macrdna_peer_reply_simple(struct macrdna_peer *peer, uint16_t op,
				 uint32_t req_id, int32_t status,
				 const void *payload, uint32_t payload_len)
{
	struct macrdna_reply_spec spec = {
		.op        = op,
		.req_id    = req_id,
		.flags     = 0,
		.status    = status,
		.part0     = payload,
		.part0_len = payload_len,
		.part1     = NULL,
		.part1_len = 0,
		.slab_mask = 0,
	};
	return macrdna_peer_reply(peer, &spec);
}

void macrdna_peer_shutdown(struct macrdna_peer *peer)
{
	if (!peer)
		return;
	atomic_store_explicit(&peer->closed, true, memory_order_release);
	signal_wake_fd(atomic_load_explicit(&peer->wake_wr, memory_order_acquire));
	int fd = atomic_load_explicit(&peer->fd, memory_order_acquire);
	if (fd >= 0)
		(void)shutdown(fd, SHUT_RDWR);
}

/* ------------------------------------------------------------------------- */
/* Client Seam (Multiplexed Reader Thread & Sync-Only Engine)                */
/* ------------------------------------------------------------------------- */

struct pending_req {
	struct pending_req      *next;
	uint32_t                 req_id;
	uint16_t                 op;
	pthread_cond_t           cv;
	bool                     in_list;
	bool                     done;
	int32_t                  err;
	struct macrdna_rpc_reply *rep;
};

struct macrdna_client {
	int                 sock;
	int                 wake_rd;
	atomic_int          wake_wr;
	bool                sync_only;
	bool                reader_started;
	bool                closing;
	uint32_t            timeout_ms;
	unsigned int        active_calls;
	pthread_t           reader_thread;
	pthread_mutex_t     lock;
	pthread_cond_t      close_cv;
	pthread_mutex_t     send_lock;
	pthread_mutex_t     slab_lock;
	atomic_bool         gone;
	uint32_t            next_req_id;
	struct pending_req *pending;
	int                 slab_fds[MACRDNA_MAX_WIRE_SLABS];
	uint64_t            slab_sizes[MACRDNA_MAX_WIRE_SLABS];
};

static bool is_recoverable_payload_err(int32_t rc)
{
	return rc == -MACRDNA_LX_ENOSPC || rc == -MACRDNA_LX_ENOMEM || rc == -MACRDNA_LX_EINVAL;
}

static struct macrdna_msg_hdr make_req_hdr(uint16_t op, uint32_t flags,
					  uint32_t req_id, uint32_t payload_len)
{
	struct macrdna_msg_hdr hdr = {
		.magic       = MACRDNA_WIRE_MAGIC,
		.version     = MACRDNA_WIRE_VERSION,
		.op          = op,
		.flags       = flags,
		.req_id      = req_id,
		.payload_len = payload_len,
		.status      = 0,
	};
	return hdr;
}

static uint32_t alloc_req_id_locked(struct macrdna_client *cli)
{
	uint32_t id = cli->next_req_id++;
	if (cli->next_req_id == 0)
		cli->next_req_id = 1;
	return id;
}

static int32_t client_enter_call(struct macrdna_client *cli)
{
	pthread_mutex_lock(&cli->lock);
	if (cli->closing) {
		pthread_mutex_unlock(&cli->lock);
		return -MACRDNA_LX_ESHUTDOWN;
	}
	cli->active_calls++;
	pthread_mutex_unlock(&cli->lock);
	return 0;
}

static void client_leave_call(struct macrdna_client *cli)
{
	pthread_mutex_lock(&cli->lock);
	cli->active_calls--;
	if (cli->active_calls == 0)
		pthread_cond_broadcast(&cli->close_cv);
	pthread_mutex_unlock(&cli->lock);
}

static void unlink_pending_locked(struct macrdna_client *cli, struct pending_req *target)
{
	for (struct pending_req **link = &cli->pending; *link; link = &(*link)->next) {
		if (*link == target) {
			*link = target->next;
			break;
		}
	}
	target->in_list = false;
}

static void fail_all_pending_locked(struct macrdna_client *cli, int32_t err)
{
	while (cli->pending) {
		struct pending_req *p = cli->pending;
		cli->pending = p->next;
		p->in_list = false;
		p->err     = err;
		p->done    = true;
		pthread_cond_broadcast(&p->cv);
	}
}

static int32_t read_and_install_slabs(struct macrdna_client *cli, int fd,
				      const struct macrdna_msg_hdr *hdr,
				      int *rfds, unsigned int nrfds,
				      uint32_t *op_len_out,
				      const struct recv_wait_ctx *rctx)
{
	if (!(hdr->flags & MACRDNA_FLAG_HAS_SLAB_FDS)) {
		if (nrfds > 0) {
			close_fd_array(rfds, nrfds);
			return -MACRDNA_LX_EPROTO;
		}
		*op_len_out = hdr->payload_len;
		return 0;
	}

	if (nrfds == 0 || nrfds > MACRDNA_MAX_WIRE_SLABS ||
	    hdr->payload_len < sizeof(struct macrdna_slab_bundle_hdr)) {
		close_fd_array(rfds, nrfds);
		return -MACRDNA_LX_EPROTO;
	}

	struct macrdna_slab_bundle_hdr bh;
	int32_t rc = recv_all(fd, &bh, sizeof(bh), rctx);
	if (rc != 0) {
		close_fd_array(rfds, nrfds);
		return rc;
	}

	uint64_t desc_bytes = (uint64_t)bh.nslab_fds * sizeof(struct macrdna_slab_desc);
	uint64_t bundle_bytes = sizeof(bh) + desc_bytes;
	if (bh.nslab_fds != nrfds || bh.reserved != 0 || bundle_bytes > hdr->payload_len) {
		close_fd_array(rfds, nrfds);
		return -MACRDNA_LX_EPROTO;
	}

	struct macrdna_slab_desc descs[MACRDNA_MAX_WIRE_SLABS];
	rc = recv_all(fd, descs, (size_t)desc_bytes, rctx);
	if (rc != 0) {
		close_fd_array(rfds, nrfds);
		return rc;
	}

	uint32_t seen_mask = 0;
	for (unsigned int i = 0; i < nrfds; i++) {
		uint32_t sid = descs[i].slab_id;
		if (sid >= MACRDNA_MAX_WIRE_SLABS ||
		    descs[i].reserved != 0 ||
		    descs[i].slab_size == 0 ||
		    (seen_mask & (1u << sid)) != 0) {
			close_fd_array(rfds, nrfds);
			return -MACRDNA_LX_EPROTO;
		}
		seen_mask |= (1u << sid);
	}

	/*
	 * Slab slots are write-once for the life of the client connection so
	 * concurrent macrdna_client_map() snapshots can never race against close().
	 */
	pthread_mutex_lock(&cli->slab_lock);
	for (unsigned int i = 0; i < nrfds; i++) {
		if (cli->slab_fds[descs[i].slab_id] >= 0) {
			pthread_mutex_unlock(&cli->slab_lock);
			close_fd_array(rfds, nrfds);
			return -MACRDNA_LX_EPROTO;
		}
	}
	for (unsigned int i = 0; i < nrfds; i++) {
		uint32_t sid = descs[i].slab_id;
		cli->slab_fds[sid]   = rfds[i];
		cli->slab_sizes[sid] = descs[i].slab_size;
		rfds[i] = -1;
	}
	pthread_mutex_unlock(&cli->slab_lock);

	*op_len_out = hdr->payload_len - (uint32_t)bundle_bytes;
	return 0;
}

static int32_t recv_reply_head(struct macrdna_client *cli, int fd,
			       bool check_match, uint16_t expected_op, uint32_t expected_id,
			       struct macrdna_msg_hdr *hdr_out, uint32_t *op_len_out,
			       const struct recv_wait_ctx *rctx)
{
	int rfds[MACRDNA_MAX_WIRE_SLABS];
	unsigned int nrfds = 0;

	int32_t rc = recv_hdr_with_fds(fd, hdr_out, rfds, MACRDNA_MAX_WIRE_SLABS,
				       &nrfds, rctx);
	if (rc != 0)
		return rc;

	if (hdr_out->magic != MACRDNA_WIRE_MAGIC ||
	    hdr_out->version != MACRDNA_WIRE_VERSION ||
	    hdr_out->payload_len > MACRDNA_MAX_PAYLOAD_BYTES ||
	    (check_match && (hdr_out->op != expected_op || hdr_out->req_id != expected_id))) {
		close_fd_array(rfds, nrfds);
		return -MACRDNA_LX_EPROTO;
	}

	return read_and_install_slabs(cli, fd, hdr_out, rfds, nrfds, op_len_out, rctx);
}

static int32_t read_op_payload(int fd, uint32_t op_len,
			       struct macrdna_rpc_reply *rep,
			       const struct recv_wait_ctx *rctx)
{
	if (!rep)
		return (op_len > 0) ? recv_discard(fd, op_len, rctx) : 0;

	rep->payload_len = op_len;

	if (rep->part0_cap > 0) {
		if (!rep->part0 || (rep->part1_cap > 0 && !rep->part1)) {
			int32_t drc = (op_len > 0) ? recv_discard(fd, op_len, rctx) : 0;
			return drc ? drc : -MACRDNA_LX_EINVAL;
		}
		uint32_t n0 = (op_len < rep->part0_cap) ? op_len : rep->part0_cap;
		if (n0 > 0) {
			int32_t rc = recv_all(fd, rep->part0, n0, rctx);
			if (rc != 0)
				return rc;
		}
		uint32_t rem = op_len - n0;
		uint32_t n1 = (rem < rep->part1_cap) ? rem : rep->part1_cap;
		if (n1 > 0) {
			int32_t rc = recv_all(fd, rep->part1, n1, rctx);
			if (rc != 0)
				return rc;
		}
		rem -= n1;
		if (rem > 0) {
			int32_t drc = recv_discard(fd, rem, rctx);
			return drc ? drc : -MACRDNA_LX_ENOSPC;
		}
		return 0;
	}

	/* Heap-allocated reply mode (part0_cap == 0) */
	rep->part0 = NULL;
	if (op_len == 0)
		return 0;

	uint8_t *buf = (uint8_t *)malloc(op_len);
	if (!buf) {
		int32_t drc = recv_discard(fd, op_len, rctx);
		return drc ? drc : -MACRDNA_LX_ENOMEM;
	}
	int32_t rc = recv_all(fd, buf, op_len, rctx);
	if (rc != 0) {
		free(buf);
		return rc;
	}
	rep->part0 = buf;
	return 0;
}

static void *client_reader_main(void *arg)
{
	struct macrdna_client *cli = (struct macrdna_client *)arg;
	int fd = cli->sock;
	struct recv_wait_ctx rctx = {
		.wake_rd     = cli->wake_rd,
		.has_timeout = false,
		.deadline_ns = 0,
	};
	int32_t fail_err = -MACRDNA_LX_ENODEV;

	for (;;) {
		struct macrdna_msg_hdr hdr;
		uint32_t op_len = 0;

		/*
		 * Always install Wire v2 Slab Bundle BEFORE req_id demux so
		 * cached slab fds stay synchronized with macrdnad's sent_slabs_mask
		 * and are visible before the waiter wakes up.
		 */
		int32_t rc = recv_reply_head(cli, fd, false, 0, 0, &hdr, &op_len, &rctx);
		if (rc != 0) {
			if (rc == -MACRDNA_LX_EPROTO)
				fail_err = -MACRDNA_LX_EPROTO;
			break;
		}

		/* Claim matching pending waiter while keeping its stack buffers alive */
		struct pending_req *match = NULL;
		pthread_mutex_lock(&cli->lock);
		for (struct pending_req **link = &cli->pending; *link; link = &(*link)->next) {
			if ((*link)->req_id == hdr.req_id) {
				match = *link;
				*link = match->next;
				match->in_list = false;
				break;
			}
		}
		pthread_mutex_unlock(&cli->lock);

		if (match && hdr.op != match->op) {
			pthread_mutex_lock(&cli->lock);
			match->err  = -MACRDNA_LX_EPROTO;
			match->done = true;
			pthread_cond_signal(&match->cv);
			pthread_mutex_unlock(&cli->lock);
			fail_err = -MACRDNA_LX_EPROTO;
			break;
		}

		struct macrdna_rpc_reply *rep = match ? match->rep : NULL;
		if (rep) {
			rep->status = hdr.status;
			rep->flags  = hdr.flags;
		}

		int32_t prc = read_op_payload(fd, op_len, rep, &rctx);
		bool fatal = (prc != 0 && !is_recoverable_payload_err(prc));

		if (match) {
			pthread_mutex_lock(&cli->lock);
			match->err  = fatal ? -MACRDNA_LX_ENODEV : prc;
			match->done = true;
			pthread_cond_signal(&match->cv);
			pthread_mutex_unlock(&cli->lock);
		}
		if (fatal)
			break;
	}

	atomic_store_explicit(&cli->gone, true, memory_order_release);
	if (fd >= 0)
		(void)shutdown(fd, SHUT_RDWR);
	pthread_mutex_lock(&cli->lock);
	fail_all_pending_locked(cli, fail_err);
	pthread_mutex_unlock(&cli->lock);
	return NULL;
}

int32_t macrdna_client_open(const struct macrdna_client_opts *opts, struct macrdna_client **out)
{
	if (!out)
		return -MACRDNA_LX_EINVAL;
	*out = NULL;

	struct macrdna_client_opts def = {0};
	if (!opts)
		opts = &def;

	bool sync_only = (opts->flags & MACRDNA_CLIENT_SYNC_ONLY) != 0;
	bool adopt_fd  = (opts->flags & MACRDNA_CLIENT_ADOPT_FD) != 0;
	int fd = -1;

	if (adopt_fd) {
		if (opts->adopted_fd < 0)
			return -MACRDNA_LX_EBADF;
		fd = opts->adopted_fd;
	} else {
		const char *path = opts->sock_path;
		if (!path || !path[0])
			path = getenv("MACRDNA_SOCKET");
		if (!path || !path[0])
			path = MACRDNA_DEFAULT_SOCK_PATH;

		struct sockaddr_un addr;
		memset(&addr, 0, sizeof(addr));
		addr.sun_family = AF_UNIX;
		if (strlen(path) >= sizeof(addr.sun_path))
			return -MACRDNA_LX_ENAMETOOLONG;
		strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);

		fd = socket(AF_UNIX, SOCK_STREAM, 0);
		if (fd < 0)
			return wire_err_from_sys(errno, false);
		if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
			int err = errno;
			close(fd);
			return wire_err_from_sys(err, false);
		}
	}

	uint32_t buf_bytes = opts->sock_buf_bytes;
	if (buf_bytes == 0 && !sync_only)
		buf_bytes = MACRDNA_DEFAULT_SOCK_BUF;
	/* Apply SO_RCVTIMEO only in sync-only mode; async mode uses per-call timedwait */
	configure_socket(fd, buf_bytes, opts->timeout_ms, sync_only);

	int wp[2];
	if (create_wake_pipe(wp) != 0) {
		int err = errno;
		if (!adopt_fd)
			close(fd);
		return wire_err_from_sys(err, false);
	}

	struct macrdna_client *cli = (struct macrdna_client *)calloc(1, sizeof(*cli));
	if (!cli) {
		close(wp[0]);
		close(wp[1]);
		if (!adopt_fd)
			close(fd);
		return -MACRDNA_LX_ENOMEM;
	}

	cli->sock        = fd;
	cli->wake_rd     = wp[0];
	atomic_init(&cli->wake_wr, wp[1]);
	cli->sync_only   = sync_only;
	cli->timeout_ms  = opts->timeout_ms;
	cli->next_req_id = 1;
	atomic_store(&cli->gone, false);
	pthread_mutex_init(&cli->lock, NULL);
	pthread_cond_init(&cli->close_cv, NULL);
	pthread_mutex_init(&cli->send_lock, NULL);
	pthread_mutex_init(&cli->slab_lock, NULL);
	for (unsigned int i = 0; i < MACRDNA_MAX_WIRE_SLABS; i++) {
		cli->slab_fds[i]   = -1;
		cli->slab_sizes[i] = 0;
	}

	if (!sync_only) {
		if (pthread_create(&cli->reader_thread, NULL, client_reader_main, cli) != 0) {
			pthread_mutex_destroy(&cli->slab_lock);
			pthread_mutex_destroy(&cli->send_lock);
			pthread_cond_destroy(&cli->close_cv);
			pthread_mutex_destroy(&cli->lock);
			close(wp[0]);
			close(wp[1]);
			if (!adopt_fd)
				close(fd);
			free(cli);
			return -MACRDNA_LX_ENOMEM;
		}
		cli->reader_started = true;
	}

	*out = cli;
	return 0;
}

static int32_t send_request_frame(int fd, const struct macrdna_msg_hdr *hdr,
				  const struct macrdna_rpc_req *req, bool has_timeout)
{
	struct iovec iov[3];
	int iovcnt = 0;
	iov[iovcnt].iov_base = (void *)hdr;
	iov[iovcnt].iov_len  = sizeof(*hdr);
	iovcnt++;
	if (req->part0_len > 0) {
		iov[iovcnt].iov_base = (void *)req->part0;
		iov[iovcnt].iov_len  = req->part0_len;
		iovcnt++;
	}
	if (req->part1_len > 0) {
		iov[iovcnt].iov_base = (void *)req->part1;
		iov[iovcnt].iov_len  = req->part1_len;
		iovcnt++;
	}
	return send_iov_all(fd, iov, iovcnt, has_timeout);
}

static int wait_pending_locked(struct pending_req *p, pthread_mutex_t *lock,
			       uint32_t timeout_ms)
{
	if (timeout_ms == 0) {
		while (!p->done)
			pthread_cond_wait(&p->cv, lock);
		return 0;
	}

#ifdef __APPLE__
	struct timespec start;
	clock_gettime(CLOCK_MONOTONIC, &start);
	uint64_t deadline_ns = (uint64_t)start.tv_sec * 1000000000ULL +
			       (uint64_t)start.tv_nsec +
			       (uint64_t)timeout_ms * 1000000ULL;
	while (!p->done) {
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		uint64_t now_ns = (uint64_t)now.tv_sec * 1000000000ULL +
				  (uint64_t)now.tv_nsec;
		if (now_ns >= deadline_ns)
			return ETIMEDOUT;
		uint64_t rem_ns = deadline_ns - now_ns;
		struct timespec rel = {
			.tv_sec  = (time_t)(rem_ns / 1000000000ULL),
			.tv_nsec = (long)(rem_ns % 1000000000ULL),
		};
		int wrc = pthread_cond_timedwait_relative_np(&p->cv, lock, &rel);
		if (wrc == ETIMEDOUT && !p->done)
			return ETIMEDOUT;
	}
	return 0;
#else
	struct timespec abs_ts;
	clock_gettime(CLOCK_REALTIME, &abs_ts);
	uint64_t ns = (uint64_t)abs_ts.tv_nsec +
		      (uint64_t)(timeout_ms % 1000u) * 1000000ULL;
	abs_ts.tv_sec  += (time_t)(timeout_ms / 1000u) + (time_t)(ns / 1000000000ULL);
	abs_ts.tv_nsec  = (long)(ns % 1000000000ULL);
	while (!p->done) {
		int wrc = pthread_cond_timedwait(&p->cv, lock, &abs_ts);
		if (wrc == ETIMEDOUT && !p->done)
			return ETIMEDOUT;
	}
	return 0;
#endif
}

static int32_t client_call_sync(struct macrdna_client *cli,
				const struct macrdna_rpc_req *req,
				struct macrdna_rpc_reply *rep,
				uint32_t total_req, bool noreply)
{
	bool has_timeout = (cli->timeout_ms > 0);
	pthread_mutex_lock(&cli->send_lock);
	if (atomic_load_explicit(&cli->gone, memory_order_acquire) || cli->sock < 0) {
		pthread_mutex_unlock(&cli->send_lock);
		return -MACRDNA_LX_ENODEV;
	}

	uint32_t id = noreply ? 0u : alloc_req_id_locked(cli);
	struct macrdna_msg_hdr hdr = make_req_hdr(req->op, req->flags, id, total_req);

	int32_t rc = send_request_frame(cli->sock, &hdr, req, has_timeout);
	if (rc != 0) {
		atomic_store_explicit(&cli->gone, true, memory_order_release);
		pthread_mutex_unlock(&cli->send_lock);
		return rc;
	}
	if (noreply) {
		pthread_mutex_unlock(&cli->send_lock);
		return 0;
	}

	struct recv_wait_ctx rctx = {
		.wake_rd     = cli->wake_rd,
		.has_timeout = has_timeout,
		.deadline_ns = has_timeout
			       ? (monotonic_now_ns() + (uint64_t)cli->timeout_ms * 1000000ULL)
			       : 0ULL,
	};
	struct macrdna_msg_hdr rhdr;
	uint32_t op_len = 0;
	rc = recv_reply_head(cli, cli->sock, true, req->op, id, &rhdr, &op_len, &rctx);
	if (rc != 0) {
		atomic_store_explicit(&cli->gone, true, memory_order_release);
		pthread_mutex_unlock(&cli->send_lock);
		return rc;
	}

	rep->status = rhdr.status;
	rep->flags  = rhdr.flags;
	rc = read_op_payload(cli->sock, op_len, rep, &rctx);
	if (rc != 0 && !is_recoverable_payload_err(rc))
		atomic_store_explicit(&cli->gone, true, memory_order_release);
	pthread_mutex_unlock(&cli->send_lock);
	return rc;
}

static int32_t client_call_async(struct macrdna_client *cli,
				 const struct macrdna_rpc_req *req,
				 struct macrdna_rpc_reply *rep,
				 uint32_t total_req, bool noreply)
{
	bool has_timeout = (cli->timeout_ms > 0);
	if (noreply) {
		if (atomic_load_explicit(&cli->gone, memory_order_acquire) || cli->sock < 0)
			return -MACRDNA_LX_ENODEV;

		struct macrdna_msg_hdr hdr = make_req_hdr(req->op, req->flags, 0u, total_req);
		pthread_mutex_lock(&cli->send_lock);
		int32_t sr = -MACRDNA_LX_ENODEV;
		if (!atomic_load_explicit(&cli->gone, memory_order_acquire) && cli->sock >= 0) {
			sr = send_request_frame(cli->sock, &hdr, req, has_timeout);
			if (sr != 0) {
				atomic_store_explicit(&cli->gone, true, memory_order_release);
				signal_wake_fd(atomic_load_explicit(&cli->wake_wr, memory_order_acquire));
				(void)shutdown(cli->sock, SHUT_RDWR);
				sr = -MACRDNA_LX_ENODEV;
			}
		}
		pthread_mutex_unlock(&cli->send_lock);
		return sr;
	}

	struct pending_req pending;
	memset(&pending, 0, sizeof(pending));
	pthread_cond_init(&pending.cv, NULL);
	pending.op  = req->op;
	pending.rep = rep;

	int32_t rc = 0;

	pthread_mutex_lock(&cli->lock);
	if (cli->closing) {
		pthread_mutex_unlock(&cli->lock);
		rc = -MACRDNA_LX_ESHUTDOWN;
		goto out;
	}
	if (atomic_load_explicit(&cli->gone, memory_order_acquire) || cli->sock < 0) {
		pthread_mutex_unlock(&cli->lock);
		rc = -MACRDNA_LX_ENODEV;
		goto out;
	}
	uint32_t id = alloc_req_id_locked(cli);
	pending.req_id  = id;
	pending.in_list = true;
	pending.next    = cli->pending;
	cli->pending    = &pending;
	pthread_mutex_unlock(&cli->lock);

	struct macrdna_msg_hdr hdr = make_req_hdr(req->op, req->flags, id, total_req);

	pthread_mutex_lock(&cli->send_lock);
	int32_t sr = send_request_frame(cli->sock, &hdr, req, has_timeout);
	if (sr != 0) {
		atomic_store_explicit(&cli->gone, true, memory_order_release);
		signal_wake_fd(atomic_load_explicit(&cli->wake_wr, memory_order_acquire));
		(void)shutdown(cli->sock, SHUT_RDWR);
	}
	pthread_mutex_unlock(&cli->send_lock);

	pthread_mutex_lock(&cli->lock);
	if (sr != 0) {
		if (pending.in_list) {
			unlink_pending_locked(cli, &pending);
			pthread_mutex_unlock(&cli->lock);
			rc = -MACRDNA_LX_ENODEV;
			goto out;
		}
		/* Reader thread already claimed pending; wait until it finishes touching rep */
		while (!pending.done)
			pthread_cond_wait(&pending.cv, &cli->lock);
		int32_t perr = pending.err;
		pthread_mutex_unlock(&cli->lock);
		if (rep->part0_cap == 0 && rep->part0) {
			free(rep->part0);
			rep->part0 = NULL;
		}
		rc = perr ? perr : -MACRDNA_LX_ENODEV;
		goto out;
	}

	int wrc = wait_pending_locked(&pending, &cli->lock, cli->timeout_ms);
	if (wrc == ETIMEDOUT && !pending.done) {
		if (pending.in_list) {
			unlink_pending_locked(cli, &pending);
			pthread_mutex_unlock(&cli->lock);
			rc = -MACRDNA_LX_ETIMEDOUT;
			goto out;
		}
		/* Reader already claimed pending and is reading payload into rep; let it finish */
		while (!pending.done)
			pthread_cond_wait(&pending.cv, &cli->lock);
	}
	rc = pending.err;
	pthread_mutex_unlock(&cli->lock);

out:
	pthread_cond_destroy(&pending.cv);
	return rc;
}

int32_t macrdna_client_call_ex(struct macrdna_client *cli,
			      const struct macrdna_rpc_req *req,
			      struct macrdna_rpc_reply *rep)
{
	if (!cli || !req)
		return -MACRDNA_LX_EINVAL;
	if ((req->part0_len > 0 && !req->part0) ||
	    (req->part1_len > 0 && !req->part1))
		return -MACRDNA_LX_EINVAL;
	uint64_t total_req = (uint64_t)req->part0_len + (uint64_t)req->part1_len;
	if (total_req > MACRDNA_MAX_PAYLOAD_BYTES)
		return -MACRDNA_LX_E2BIG;

	bool noreply = (req->flags & MACRDNA_FLAG_NOREPLY) != 0;
	if (!noreply) {
		if (!rep)
			return -MACRDNA_LX_EINVAL;
		if (rep->part0_cap > 0 &&
		    (!rep->part0 || (rep->part1_cap > 0 && !rep->part1)))
			return -MACRDNA_LX_EINVAL;
		rep->status      = 0;
		rep->flags       = 0;
		rep->payload_len = 0;
		if (rep->part0_cap == 0)
			rep->part0 = NULL;
	}

	int32_t erc = client_enter_call(cli);
	if (erc != 0)
		return erc;

	int32_t rc = cli->sync_only
		? client_call_sync(cli, req, rep, (uint32_t)total_req, noreply)
		: client_call_async(cli, req, rep, (uint32_t)total_req, noreply);

	client_leave_call(cli);
	return rc;
}

int32_t macrdna_client_call(struct macrdna_client *cli, uint16_t op,
			   const void *req, uint32_t req_len,
			   void *resp, uint32_t resp_len)
{
	struct macrdna_rpc_req rpc = {
		.op        = op,
		.flags     = 0,
		.part0     = req,
		.part0_len = req_len,
		.part1     = NULL,
		.part1_len = 0,
	};
	struct macrdna_rpc_reply rep = {
		.part0     = (resp_len > 0) ? (uint8_t *)resp : NULL,
		.part0_cap = resp_len,
	};

	int32_t rc = macrdna_client_call_ex(cli, &rpc, &rep);
	if (resp_len == 0 && rep.part0)
		free(rep.part0);
	if (rc != 0)
		return rc;
	if (rep.status != 0)
		return rep.status;
	if (resp_len > 0 && rep.payload_len < resp_len)
		return -MACRDNA_LX_EPROTO;
	return 0;
}

int macrdna_client_bar_rw(struct macrdna_client *cli, uint32_t bar,
			 uint64_t offset, uint32_t width,
			 bool is_write, uint64_t *val)
{
	if (!cli || !val)
		return -1;
	if (width != 1u && width != 2u && width != 4u && width != 8u)
		return -1;

	struct macrdna_lx_bar_rw_req req = {
		.bar      = bar,
		.width    = width,
		.is_write = is_write ? 1u : 0u,
		.reserved = 0,
		.offset   = offset,
		.value    = is_write ? *val : 0u,
	};
	if (is_write) {
		struct macrdna_rpc_req rpc = {
			.op        = MACRDNA_OP_LX_BAR_RW,
			.flags     = MACRDNA_FLAG_NOREPLY,
			.part0     = &req,
			.part0_len = sizeof(req),
		};
		return (macrdna_client_call_ex(cli, &rpc, NULL) == 0) ? 0 : -1;
	}

	struct macrdna_lx_bar_rw_resp resp = {0};
	if (macrdna_client_call(cli, MACRDNA_OP_LX_BAR_RW,
			       &req, sizeof(req),
			       &resp, sizeof(resp)) != 0)
		return -1;
	*val = resp.value;
	return 0;
}

int32_t macrdna_rpc_once(const char *sock_path, uint32_t timeout_ms, uint16_t op,
			const void *req, uint32_t req_len,
			void *resp, uint32_t resp_len)
{
	struct macrdna_client *cli = NULL;
	struct macrdna_client_opts opts = {
		.sock_path  = sock_path,
		.flags      = MACRDNA_CLIENT_SYNC_ONLY,
		.timeout_ms = timeout_ms,
	};
	int32_t rc = macrdna_client_open(&opts, &cli);
	if (rc != 0)
		return rc;

	rc = macrdna_client_call(cli, op, req, req_len, resp, resp_len);
	macrdna_client_close(cli);
	return rc;
}

/*
 * Address space for an unplaced mapping. mmap(NULL, ...) is only aligned to the process's host
 * page (4 KiB under Rosetta 2 x86_64 or ARM64 4 KiB VM mode), so the reservation is one client
 * page longer than asked: its start is rounded up to a client page boundary and the slivers on
 * both sides are given back, leaving what a plain mmap(NULL, length) would have mapped, aligned.
 */
int32_t macrdna_client_reserve_va(size_t length, void **base_out)
{
	if (!base_out || length == 0)
		return -MACRDNA_LX_EINVAL;

	/* The host page, not getpagesize(): macrdna_client_page.h makes that one answer 16 KiB.
	 * keep is the length in whole host pages, as mmap() would map it. */
	const long raw_page = sysconf(_SC_PAGESIZE);
	if (raw_page <= 0)
		return -MACRDNA_LX_EINVAL;
	const size_t host_page = (size_t)raw_page;
	if ((host_page & (host_page - 1u)) != 0u)
		return -MACRDNA_LX_EINVAL;
	if (length > SIZE_MAX - (host_page - 1u))
		return -MACRDNA_LX_ENOMEM;
	const size_t keep = (length + (host_page - 1u)) & ~(host_page - 1u);
	if (keep > SIZE_MAX - MACRDNA_CLIENT_PAGE_SIZE)
		return -MACRDNA_LX_ENOMEM;

	void *raw = mmap(NULL, keep + MACRDNA_CLIENT_PAGE_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANON,
	                 -1, 0);
	if (raw == MAP_FAILED)
		return wire_err_from_sys(errno, false);

	uint8_t *base = (uint8_t *)(((uintptr_t)raw + (MACRDNA_CLIENT_PAGE_SIZE - 1u)) &
	                            ~(uintptr_t)(MACRDNA_CLIENT_PAGE_SIZE - 1u));
	const size_t head = (size_t)(base - (uint8_t *)raw);
	if (head > 0u)
		(void)munmap(raw, head);
	/* raw is keep + one client page long, so what follows base + keep is that page less head. */
	(void)munmap(base + keep, MACRDNA_CLIENT_PAGE_SIZE - head);

	*base_out = base;
	return 0;
}

static int32_t client_map_impl(struct macrdna_client *cli,
			       const struct macrdna_map_req *req,
			       void **va_out)
{
	/* Snapshot slab fds & sizes once so pre-validation and mmap run lock-free */
	int fds[MACRDNA_MAX_WIRE_SLABS];
	uint64_t sizes[MACRDNA_MAX_WIRE_SLABS];
	pthread_mutex_lock(&cli->slab_lock);
	memcpy(fds, cli->slab_fds, sizeof(fds));
	memcpy(sizes, cli->slab_sizes, sizeof(sizes));
	pthread_mutex_unlock(&cli->slab_lock);

	uint64_t total = 0;
	for (uint32_t i = 0; i < req->nextents; i++) {
		const struct macrdna_mmap_extent *e = &req->extents[i];
		if (e->backing != MACRDNA_RANGE_CPU || e->bytes == 0)
			return -MACRDNA_LX_EINVAL;
		if (e->slab_or_bar >= MACRDNA_MAX_WIRE_SLABS || fds[e->slab_or_bar] < 0)
			return -MACRDNA_LX_EBADF;
		uint64_t ssz = sizes[e->slab_or_bar];
		if (e->offset > ssz || e->bytes > ssz - e->offset)
			return -MACRDNA_LX_EINVAL;
		if (total > UINT64_MAX - e->bytes)
			return -MACRDNA_LX_EOVERFLOW;
		total += e->bytes;
	}
	if (total != req->length)
		return -MACRDNA_LX_EINVAL;

	/* Fast path: a single unplaced extent maps the slab shm fd directly when the host page
	 * guarantees client-page alignment. Processes with 4 KiB host pages (Rosetta 2 x86_64,
	 * or ARM64 4 KiB-page runtimes such as Wine WoW64) can receive addresses that are only
	 * 4 KiB aligned from mmap(NULL, ...), so check both sysconf(_SC_PAGESIZE) and the
	 * returned pointer alignment before skipping macrdna_client_reserve_va(). */
	if (!req->fixed_target && req->nextents == 1) {
		const long host_page = sysconf(_SC_PAGESIZE);
		if (host_page >= (long)MACRDNA_CLIENT_PAGE_SIZE) {
			const struct macrdna_mmap_extent *e = &req->extents[0];
			void *p = mmap(NULL, (size_t)req->length, req->prot, MAP_SHARED,
			               fds[e->slab_or_bar], (off_t)e->offset);
			if (p == MAP_FAILED)
				return wire_err_from_sys(errno, false);
			if (((uintptr_t)p & (MACRDNA_CLIENT_PAGE_SIZE - 1u)) == 0u) {
				*va_out = p;
				return 0;
			}
			(void)munmap(p, (size_t)req->length);
		}
	}

	void *base = req->fixed_target;
	if (!base) {
		int32_t rc = macrdna_client_reserve_va((size_t)req->length, &base);
		if (rc != 0)
			return rc;
	}

	uint64_t dst = 0;
	int32_t map_err = 0;
	for (uint32_t i = 0; i < req->nextents; i++) {
		const struct macrdna_mmap_extent *e = &req->extents[i];
		void *target = (uint8_t *)base + dst;
		void *p = mmap(target, (size_t)e->bytes, req->prot,
			       MAP_SHARED | MAP_FIXED,
			       fds[e->slab_or_bar], (off_t)e->offset);
		if (p != target) {
			map_err = wire_err_from_sys(errno, false);
			break;
		}
		dst += e->bytes;
	}

	if (map_err != 0) {
		if (!req->fixed_target) {
			(void)munmap(base, (size_t)req->length);
		} else if (dst > 0) {
			if (req->flags & MACRDNA_MAP_ROLLBACK_RESTORE_NONE) {
				void *r = mmap(base, (size_t)dst, PROT_NONE,
					       MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
				if (r == MAP_FAILED)
					(void)munmap(base, (size_t)dst);
			} else {
				(void)munmap(base, (size_t)dst);
			}
		}
		return map_err;
	}

	*va_out = base;
	return 0;
}

int32_t macrdna_client_map(struct macrdna_client *cli,
			  const struct macrdna_map_req *req,
			  void **va_out)
{
	if (!cli || !req || !va_out)
		return -MACRDNA_LX_EINVAL;
	if (req->length == 0 || req->nextents == 0 ||
	    req->nextents > MACRDNA_MAX_MMAP_EXTENTS || !req->extents)
		return -MACRDNA_LX_EINVAL;

	int32_t erc = client_enter_call(cli);
	if (erc != 0)
		return erc;

	int32_t rc = client_map_impl(cli, req, va_out);

	client_leave_call(cli);
	return rc;
}

bool macrdna_client_is_gone(const struct macrdna_client *cli)
{
	if (!cli)
		return true;
	return atomic_load_explicit(&cli->gone, memory_order_acquire);
}

void macrdna_client_close(struct macrdna_client *cli)
{
	if (!cli)
		return;

	pthread_mutex_lock(&cli->lock);
	cli->closing = true;
	atomic_store_explicit(&cli->gone, true, memory_order_release);
	fail_all_pending_locked(cli, -MACRDNA_LX_ENODEV);
	pthread_mutex_unlock(&cli->lock);

	signal_wake_fd(atomic_load_explicit(&cli->wake_wr, memory_order_acquire));
	if (cli->sock >= 0)
		(void)shutdown(cli->sock, SHUT_RDWR);

	if (cli->reader_started) {
		pthread_join(cli->reader_thread, NULL);
		cli->reader_started = false;
	}

	pthread_mutex_lock(&cli->lock);
	while (cli->active_calls > 0)
		pthread_cond_wait(&cli->close_cv, &cli->lock);
	pthread_mutex_unlock(&cli->lock);

	if (cli->sock >= 0) {
		close(cli->sock);
		cli->sock = -1;
	}
	int wfd = atomic_exchange_explicit(&cli->wake_wr, -1, memory_order_acq_rel);
	if (wfd >= 0)
		close(wfd);
	if (cli->wake_rd >= 0) {
		close(cli->wake_rd);
		cli->wake_rd = -1;
	}
	close_fd_array(cli->slab_fds, MACRDNA_MAX_WIRE_SLABS);

	pthread_mutex_destroy(&cli->slab_lock);
	pthread_mutex_destroy(&cli->send_lock);
	pthread_cond_destroy(&cli->close_cv);
	pthread_mutex_destroy(&cli->lock);
	free(cli);
}

static pthread_mutex_t g_listen_umask_lock = PTHREAD_MUTEX_INITIALIZER;

int macrdna_wire_listen_unix(const char *sock_path, int backlog)
{
	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	if (!sock_path || !sock_path[0] || strlen(sock_path) >= sizeof(addr.sun_path)) {
		errno = EINVAL;
		return -1;
	}
	if (backlog <= 0)
		backlog = 32;

	struct stat st;
	if (lstat(sock_path, &st) == 0) {
		if (!S_ISSOCK(st.st_mode)) {
			errno = EEXIST;
			return -1;
		}
		if (st.st_uid != geteuid()) {
			errno = EACCES;
			return -1;
		}
		if (unlink(sock_path) != 0 && errno != ENOENT)
			return -1;
	} else if (errno != ENOENT) {
		return -1;
	}

	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	(void)fcntl(fd, F_SETFD, FD_CLOEXEC);

	strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);
	pthread_mutex_lock(&g_listen_umask_lock);
	mode_t prev_umask = umask(0077);
	int brc = bind(fd, (struct sockaddr *)&addr, sizeof(addr));
	int berr = errno;
	umask(prev_umask);
	pthread_mutex_unlock(&g_listen_umask_lock);
	if (brc != 0) {
		close(fd);
		errno = berr;
		return -1;
	}
	if (chmod(sock_path, 0600) != 0) {
		int cerr = errno;
		close(fd);
		unlink(sock_path);
		errno = cerr;
		return -1;
	}
	if (listen(fd, backlog) != 0) {
		int lerr = errno;
		close(fd);
		unlink(sock_path);
		errno = lerr;
		return -1;
	}
	return fd;
}

int macrdna_format_gfx_target(uint32_t gfx_target_version, char *buf, size_t buf_sz)
{
	if (!buf || buf_sz < 8u || gfx_target_version == 0u)
		return -EINVAL;
	uint32_t major = gfx_target_version / 10000u;
	uint32_t minor = (gfx_target_version / 100u) % 100u;
	uint32_t step  = gfx_target_version % 100u;
	if (major == 0u || minor > 15u || step > 15u)
		return -EINVAL;
	int n = snprintf(buf, buf_sz, "gfx%u%x%x", major, minor, step);
	if (n <= 0 || (size_t)n >= buf_sz)
		return -ENAMETOOLONG;
	return 0;
}
