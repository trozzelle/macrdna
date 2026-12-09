/*
 * libFuzzer harness for the ARM64 BAR fault trap instruction decoder/emulator.
 */

#include "macrdna_bar_trap.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct fuzz_mmio_ctx {
	uint64_t base_offset;
	uint64_t max_bytes;
	uint8_t fail_mask;
	uint32_t call_idx;
};

static int fuzz_mmio_rw(void *ctx_ptr, uint32_t bar, uint64_t offset, uint32_t width, bool is_write,
                        uint64_t *val)
{
	struct fuzz_mmio_ctx *ctx = (struct fuzz_mmio_ctx *)ctx_ptr;
	(void)bar;

	if (width != 1u && width != 2u && width != 4u && width != 8u)
		abort();
	if (offset < ctx->base_offset || offset > UINT64_MAX - (uint64_t)width)
		abort();
	if (ctx->max_bytes > 0 && (offset - ctx->base_offset) + (uint64_t)width > ctx->max_bytes)
		abort();

	uint32_t bit = ctx->call_idx++;
	if (bit < 8u && ((ctx->fail_mask >> bit) & 1u) != 0u)
		return -1;

	if (!is_write)
		*val = 0x1122334455667788ULL ^ offset;
	return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	if (size < 25u)
		return 0;

	uint32_t insn = 0;
	uint32_t bar = 0;
	uint64_t offset = 0;
	uint64_t max_bytes = 0;
	memcpy(&insn, data, 4u);
	memcpy(&bar, data + 4u, 4u);
	memcpy(&offset, data + 8u, 8u);
	memcpy(&max_bytes, data + 16u, 8u);

	struct fuzz_mmio_ctx mmio_ctx = {
		.base_offset = offset,
		.max_bytes = max_bytes,
		.fail_mask = data[24u],
		.call_idx = 0,
	};

	struct macrdna_arm64_state st;
	memset(&st, 0, sizeof(st));
	size_t rem = size - 25u;
	if (rem > sizeof(st))
		rem = sizeof(st);
	if (rem > 0)
		memcpy(&st, data + 25u, rem);
	/* Keep pc away from UINT64_MAX wraparound for invariant check. */
	st.pc &= ~3ULL;
	if (st.pc > UINT64_MAX - 4ULL)
		st.pc = 0x1000ULL;

	struct macrdna_arm64_state orig = st;
	bool ok = macrdna_bar_emulate_insn_bounded(insn, bar, offset, max_bytes, &st, fuzz_mmio_rw,
	                                           &mmio_ctx);
	if (!ok) {
		if (memcmp(&st, &orig, sizeof(st)) != 0)
			abort();
	} else {
		if (st.pc != orig.pc + 4ULL)
			abort();
	}
	return 0;
}
