# ADR 0001: Uniform Slab Bundle Prefix & Telemetry Contract in Wire v2

Status: accepted

## Context

`macrdnad` serves multiple independent client transports over a single local `AF_UNIX` `SOCK_STREAM` socket (`/tmp/macrdnad.sock`): Path 1 (`libmlg_drm` / `libdrm_mlg` for Mesa RADV and HIP/AMDF), Path 2 (`libhsa-runtime64` for native HSA), and status/power tools (`macrdna-stat`, `macrdna`). Earlier RPC layouts embedded slab descriptors at opcode-specific offsets inside each reply struct, coupling `SCM_RIGHTS` file descriptor reception to individual opcodes and risking silent fd drops when new slab-returning operations were added.

In addition, supporting multiple AMD RDNA 3/4 GPUs requires exposing the live GPU ISA target (`gfx_target_version`) over telemetry without breaking binary compatibility for existing 376-byte telemetry readers.

## Decision

1. **Header-attached `SCM_RIGHTS` framing:** Every message begins with one `sendmsg()`/`recvmsg()` of exactly `sizeof(struct macrdna_msg_hdr)` bytes (`MACRDNA_WIRE_MAGIC = 0x4D52444E`, `MACRDNA_WIRE_VERSION = 2`). Any `SCM_RIGHTS` slab fds are attached exclusively to that header frame, received with `MSG_CTRUNC` checks and `FD_CLOEXEC`, and bounded (`MACRDNA_MAX_WIRE_SLABS = 16`, `MACRDNA_MAX_MMAP_EXTENTS = 4096`, `MACRDNA_MAX_PAYLOAD_BYTES = 20 MiB`).
2. **Uniform Slab Bundle prefix:** Whenever `hdr.flags & MACRDNA_FLAG_HAS_SLAB_FDS` is set on a reply, the payload starts with `struct macrdna_slab_bundle_hdr` followed by `nslab_fds` entries of `struct macrdna_slab_desc` (1:1 with the attached `SCM_RIGHTS` fds), followed immediately by the opcode-specific payload bytes.
3. **Canonical Linux errno table:** Wire status values use `0` or negated `MACRDNA_LX_*` Linux `asm-generic` errno magnitudes so macOS clients translate driver errors deterministically without host-errno drift.
4. **376-byte telemetry layout with `gfx_target_version`:** `struct macrdna_telemetry_resp` stays fixed at 376 bytes (`MACRDNA_STATIC_ASSERT`), carrying `uint32_t gfx_target_version` (KFD decimal encoding, e.g., `120001` → `gfx1201`) in the first slot of the reserved tail so `macrdna-stat --gfx-target` and `macrdna-hipcc` discover the live GPU ISA without hardcoding device tables.

## Consequences

- `SCM_RIGHTS` slab delivery and client-side slab fd caching remain completely opcode-agnostic inside `src/macrdna_wire.{h,c}` (zero `mac_linuxgpu` or `tinygpu_bridge` dependencies).
- All current and future slab-returning opcodes share one framing, validation, and extent-coalescing implementation.
- Telemetry clients built against the 376-byte struct remain wire-compatible across RDNA 3 and RDNA 4 boards.
