# Architecture

macrdna is a userspace AMD GPU driver stack for Apple Silicon. It keeps System Integrity Protection enabled by never loading kernel code of its own: PCIe access goes through the stock, Apple-signed `TinyGPU.app` DriverKit extension, and everything above it runs as ordinary user processes.

## Components

| Component | Role |
| --- | --- |
| `TinyGPU.app` (`org.tinygrad.tinygpu.driver2`) | Stock Apple-signed PCIDriverKit host (`TeamIdentifier=9YG3G8543N`). Maps BARs, provides DMA-able system memory, config space access, and function-level reset. Never modified or re-signed. |
| `macrdnad` | Persistent daemon. Runs upstream Linux `amdgpu`, `amdkfd`, DRM, and TTM (unmodified `lemonade-sdk/mac_linuxgpu`, built as a host-mode static archive) in userspace and serves clients over a Unix socket. |
| `macrdna-probe` | One-shot bring-up diagnostic: opens the GPU through the same host layer and reports probe and compute readiness. |
| `libmlg_drm` / `libdrm_mlg` | Client transport that presents a Linux DRM/KFD file interface (ioctls, `mmap`, sysfs topology) over the daemon. Mesa RADV and `libamdf` link against it. |
| `libhsa-runtime64` | Native HSA runtime over the daemon's compute path. |
| `libamdhip64` | Native macOS HIP 7 runtime built from `ROCm/hrx-system` (`libhrx` over `libamdf`). |
| `libvulkan_radeon` | Mesa 26.2.4 RADV Vulkan ICD running over `libmlg_drm` (supports universal `arm64 + x86_64` builds for Rosetta 2 Wine/CrossOver). |
| `libmacrdna_wsi_metal` | Zero-copy `VK_EXT_metal_surface` / `CAMetalLayer` presentation layer (wrapping 16 KiB-aligned DART slabs as `MTLBuffer` + linear `MTLTexture`) for displaying Vulkan swapchains on macOS windows, with `/macrdna_wsi_stats_<pid>` frame telemetry. |
| `libmacrdna_mirror` | Pure-C11 universal VRAM mirror planner and 128-bit hardware AES page fingerprinter backing opt-in RADV descriptor/IB/upload VRAM mirroring (`RADV_MACRDNA_MIRROR=1`). |
| `macrdna-display-agent` | Optional `com.macrdna.display-agent` helper that captures a virtual macOS display and blits dirty rectangles to an eGPU-attached monitor via `macrdnad --display`. |
| `libmacrdna_metal` | Zero-copy bridge between Apple Silicon Metal buffers and the GPU's DMA slabs, with an N-slot cross-GPU handoff ring. |
| `macrdna`, `macrdna-stat`, `macrdna-hipcc` | CLI, telemetry client, and HIP device-code compiler driver. |

## Request path

```text
 client process ──(Wire v2, Unix socket 0600)──▶ macrdnad ──(private 0700 socket)──▶ TinyGPU.app ──▶ PCIe / Thunderbolt
        ▲                                           │
        └───────── MAP_SHARED DART slabs (SCM_RIGHTS) ◀───────────┘
```

`macrdnad` has two client-facing paths over one socket:

- **Path 1, Linux files (`MACRDNA_OP_LX_*`):** identity, open, close, ioctl (including inline-FIFO `MACRDNA_FLAG_NOREPLY` `AMDGPU_CS` pipelining with sticky error latching and inline lock-free `AMDGPU_INFO`), `mmap`, BAR read/write, `LX_SCANOUT`, and a KFD/DRM sysfs topology blob that `libmlg_drm` materializes into a temporary directory. Used by RADV, `libdrm_mlg`, and `libamdf`.
- **Path 2, native compute (`MACRDNA_OP_HSA_*`):** buffer objects, queues, memory usage, and signals for `libhsa-runtime64`.

Telemetry (`MACRDNA_OP_TELEMETRY`), power control (`macrdna power`), and display control/surfaces (`macrdna display`, `macrdna-display-agent`) share the same socket.

## Wire v2

Framed little-endian binary RPC over `AF_UNIX` `SOCK_STREAM` with magic `0x4D52444E` (`"MRDN"`) and version `2`.

- Every message starts with one fixed-size header `sendmsg()`; file descriptors (`SCM_RIGHTS`) are attached only to that header.
- When a reply carries slabs, its payload begins with a uniform Slab Bundle prefix: a bundle header, one descriptor per attached descriptor, then the operation payload.
- Status codes are `0` or a negative canonical Linux `asm-generic` errno magnitude, so clients decode errors the same way on every host.
- Payloads are capped at 20 MiB; at most 24 slabs and 4096 mmap extents per message.
- The telemetry response is a fixed 376-byte struct that includes the live `gfx_target_version`, which `macrdna-stat --gfx-target` and `macrdna hipcc` use to pick the device ISA.

The authoritative definition is `include/macrdna/wire.h` in the installed prefix (`src/macrdna_wire.h` in the source tree).

## Memory model

- **16 KiB pages.** Apple Silicon VM and DART granularity; every shared mapping is 16 KiB aligned.
- **DART slab pool.** Stock `TinyGPU.app` can create DMA mappings but has no unmap call, so each mapping lives until the client disconnects. `macrdnad` therefore suballocates all coherent/GTT memory from a persistent, growable pool of `MAP_SHARED` slabs: `8 × 64 MiB` initially, growable to `16 × 64 MiB` by default, or `4 × 128 MiB` growable to `12 × 128 MiB` (`1536 MiB`) with `--gaming` (`--slabs`, `--max-slabs`, `--slab-mib`). The Apple DART window is roughly 2 GiB per client.
- **Fault isolation & recovery.** `macrdnad` maintains a per-client VA/CS fault journal and attributes GFX12 `gmc_v12_0` VM faults by PASID so a guilty client is isolated (`-ECANCELED` / per-queue reset) without disturbing concurrent healthy clients. Full Mode 1 ASIC reset is disabled by default (`MACRDNA_ALLOW_FULL_RESET=1` opt-in) and always blocked while any client holds a BAR mapping.
- **Zero-copy to Metal.** Slabs are handed to clients as file descriptors. `libmacrdna_metal` wraps a slab with `newBufferWithBytesNoCopy:` so Apple GPU and AMD GPU see the same bytes without a staging copy.
- **BAR access.** The BAR0 aperture is 256 MiB (no Resizable BAR API on macOS). Bulk accesses go through the driver's aperture operations; direct scalar, atomic, and NEON loads and stores to `PROT_NONE` BAR mappings are trapped by an ARM64 `SIGSEGV` fault trap and forwarded to the device.
- **Interrupts.** Stock `TinyGPU.app` has no MSI-X delivery, so `macrdnad` polls the GPU's interrupt-handler ring (`50 µs` by default, `--irq-poll-us`) and injects the interrupt into the driver.
- **No PCIe atomics** over Thunderbolt: the upstream non-atomic firmware path is used.

## Device selection

Before any reset, the bridge probes every device that `TinyGPU.app` exposes using read-only config-space reads, records them for diagnostics, and selects an AMD (`0x1002`) display or compute device. Non-AMD devices are never reset or mapped.

| Selector | Meaning |
| --- | --- |
| `auto` (default) | first AMD display/compute device |
| `index:N` | `TinyGPU` device index `N`, still required to be AMD |
| `pci:1002:XXXX` | first AMD device with that PCI device ID, for example `pci:1002:7551` |

Set it with `macrdnad --device` or `MACRDNA_DEVICE`. If no AMD device matches, `macrdnad` logs what it found and exits without touching any hardware.

## Process and security model

- **Single GPU owner.** `macrdnad` takes an exclusive `flock` on `$MACRDNA_LOCK_PATH`, else `~/.cache/macrdna/macrdnad.lock`, else `/tmp/macrdnad-<uid>.lock`, before it opens the hardware. The lock is opened `O_CLOEXEC | O_NOFOLLOW` and must be a regular, single-link file owned by the caller.
- **Same-user clients only.** The listen socket (`/tmp/macrdnad.sock`, override `MACRDNA_SOCKET`) is created `0600`, and every accepted connection's peer UID is checked with `getpeereid()`. Concurrent clients are capped at 128. On shared Macs, put the socket in a private directory.
- **Clean restarts.** Stopping `macrdnad` releases client buffer objects and queues without leaking slabs. Restarting it is safe; killing the `TinyGPU.app` DriverKit process is not.

## Bring-up and teardown

`macrdnad` opens the selected device through `TinyGPU.app`, optionally resets it, maps the BARs, builds the DART slab pool, loads firmware from external files, initializes `amdgpu` with the SMU PCIe DPM feature cleared (see [HARDWARE.md](HARDWARE.md)), starts the interrupt poller, brings up `amdkfd`, and begins accepting clients. Teardown runs in reverse order.

Firmware is never linked into the binary. `macrdnad` resolves `amdgpu/*.bin` from `--firmware-dir`, then `MACRDNA_FW_DIR`, then the user firmware directory (`$XDG_DATA_HOME/macrdna/firmware/amdgpu/`, default `~/.local/share/macrdna/firmware/amdgpu/`), and finally relative to its own executable (`<prefix>/share/macrdna/firmware/amdgpu/` when installed, or the pinned in-tree firmware directory when run from `build/`). An explicit directory that is invalid is an error; it does not fall through.

## Licensing boundary

`macrdnad` statically links GPL-2.0-only Linux kernel sources, so the binary is GPL-2.0-only. `macrdna`, `macrdna-stat`, and `libmacrdna_metal` do not link that code; they talk to `macrdnad` over the socket. See [LICENSES/THIRD_PARTY_LICENSES.md](../LICENSES/THIRD_PARTY_LICENSES.md).
