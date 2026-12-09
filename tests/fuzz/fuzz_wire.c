/*
 * libFuzzer harness for Wire v2 framing, extent coalescing, and errno codec.
 */

#include "macrdna_wire.h"

#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int fake_va_to_slab(void *ctx, const void *va, uint32_t *slab_id_out, uint64_t *slab_off_out,
                           uint64_t *slab_rem_out)
{
	(void)ctx;
	uintptr_t addr = (uintptr_t)va;
	*slab_id_out = (uint32_t)(addr & 0x3u);
	*slab_off_out = (uint64_t)(addr & 0xfffu);
	*slab_rem_out = 4096u;
	return 0;
}

static int fake_slab_fd(void *ctx, uint32_t slab_id, size_t *slab_size_out)
{
	(void)ctx;
	(void)slab_id;
	*slab_size_out = 4096u;
	return -1;
}

static void fuzz_on_request(struct macrdna_peer *peer, const struct macrdna_msg_hdr *hdr,
                            const uint8_t *payload, void *user_ctx)
{
	(void)peer;
	(void)user_ctx;
	char msg[64];
	(void)macrdna_wire_errno(hdr->status, MACRDNA_ERRNO_WIRE_TO_HOST);
	(void)macrdna_wire_strerror(hdr->status, msg, sizeof(msg));
	if (payload && hdr->payload_len > 0) {
		volatile uint8_t sink = payload[0] ^ payload[hdr->payload_len - 1u];
		(void)sink;
	}
}

static void fuzz_extents(const uint8_t *data, size_t size)
{
	struct macrdna_slab_ops ops = {
		.ctx = NULL,
		.va_to_slab = fake_va_to_slab,
		.slab_fd = fake_slab_fd,
	};
	struct macrdna_extents ext;
	macrdna_extents_init(&ext, &ops);

	size_t pos = 0;
	while (pos + 18u <= size) {
		uint32_t backing = (uint32_t)(data[pos] % 3u);
		uint32_t bar = (uint32_t)(data[pos + 1u] % 6u);
		uint64_t addr = 0;
		uint64_t bytes = 0;
		memcpy(&addr, data + pos + 2u, sizeof(addr));
		memcpy(&bytes, data + pos + 10u, sizeof(bytes));
		bytes &= 0x1ffffu;
		(void)macrdna_extents_add(&ext, backing, bar, addr, bytes);
		pos += 18u;
	}

	macrdna_extents_destroy(&ext);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	if (size == 0 || size > 16384u)
		return 0;

	if (size >= 4u) {
		int32_t err = 0;
		char msg[64];
		memcpy(&err, data, sizeof(err));
		(void)macrdna_wire_errno(err, MACRDNA_ERRNO_HOST_TO_WIRE);
		(void)macrdna_wire_errno(err, MACRDNA_ERRNO_WIRE_TO_HOST);
		(void)macrdna_wire_strerror(err, msg, sizeof(msg));
	}

	fuzz_extents(data, size);

	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
		return 0;

	int flags = fcntl(sv[0], F_GETFL, 0);
	if (flags >= 0)
		(void)fcntl(sv[0], F_SETFL, flags | O_NONBLOCK);

	size_t sent = 0;
	while (sent < size) {
		ssize_t n = send(sv[0], data + sent, size - sent, 0);
		if (n <= 0)
			break;
		sent += (size_t)n;
	}
	(void)shutdown(sv[0], SHUT_WR);

	struct macrdna_peer_callbacks cb = {
		.on_open = NULL,
		.on_request = fuzz_on_request,
		.on_disconnect = NULL,
	};
	(void)macrdna_peer_serve(sv[1], NULL, &cb, NULL);
	close(sv[0]);
	return 0;
}
