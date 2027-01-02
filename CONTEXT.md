# CONTEXT.md: Terminology and Boundaries

Canonical vocabulary for macrdna. Use these terms in code, docs, and reviews.

## Terms

| Term | Meaning |
| --- | --- |
| **macrdna** | The whole project: daemon, SDK, CLI, and recipes. |
| **`macrdnad`** | The persistent userspace daemon that runs Linux `amdgpu` + `amdkfd` and serves clients. GPL-2.0-only as a binary. |
| **`TinyGPU.app`** | The stock Apple-signed PCIDriverKit host. The only component with PCIe access. Never modified. |
| **Bridge** | `tinygpu_bridge`: `macrdnad`'s client for `TinyGPU.app`'s Unix-socket protocol, including AMD-only device selection. |
| **`mac_linuxgpu`** | Upstream `lemonade-sdk/mac_linuxgpu`, fetched unmodified at a pinned commit and staged into `build/mac_linuxgpu-src` with `patches/mac_linuxgpu/*.patch` before building the host-mode static archive. |
| **Wire v2** | The framed binary RPC between clients and `macrdnad`: magic `"MRDN"`, version 2, `SCM_RIGHTS` slab descriptors. |
| **Path 1 / Path 2** | Path 1: Linux DRM/KFD file semantics (`libmlg_drm`). Path 2: native HSA compute (`libhsa-runtime64`). |
| **DART slab** | A 16 KiB-aligned `MAP_SHARED` block of device-visible memory from the persistent slab pool. |
| **Slab pool** | Growable set of slabs (`8 x 64 MiB` to `16 x 64 MiB` by default, or `4 x 128 MiB` to `12 x 128 MiB` under `--gaming`) from which all GTT/coherent memory is suballocated. |
| **BAR fault trap** | ARM64 `SIGSEGV` handler that decodes and forwards direct loads and stores to `PROT_NONE` BAR mappings. |
| **IH poller** | The userspace interrupt-ring poller (`50 us`) that replaces MSI-X. |
| **Metal WSI** | `libmacrdna_wsi_metal`: zero-copy `VK_EXT_metal_surface` / `CAMetalLayer` presentation layer (`MTLBuffer` + linear `MTLTexture` over DART slabs) for RADV Vulkan windows on the Mac display. |
| **Display engine & agent** | Optional `macrdnad --display` KMS/DCN direct scanout (`macrdna display`) plus `macrdna-display-agent` (`com.macrdna.display-agent`) for macOS desktop mirroring onto an eGPU-attached monitor. |
| **VRAM mirror** | Opt-in (`RADV_MACRDNA_MIRROR=1`) RADV descriptor/IB/upload mirroring into VRAM via `libmacrdna_mirror` and in-stream GFX12 `CP_DMA` + DRM timeline syncobj ordering. |
| **SDK prefix** | The relocatable install tree (`~/.local/macrdna` for `install.sh`, `/opt/macrdna` for `.pkg`, or Homebrew `libexec`). |
| **Runtime** | An optional SDK component: `hip`, `radv` (with optional `--universal` `arm64 + x86_64` slices), `hsa`, `firmware-all`, or `tinygpu`. |
| **Recipe / app** | An opt-in third-party build (`llama`, `sd`, `loom`, `gaming`) installed under `<prefix>/apps/<app>/`. |
| **Metal fabric** | `libmacrdna_metal`: zero-copy `MTLBuffer` wrapping of slabs plus the cross-GPU ring. |
| **Hardware-verified** | Run end to end by the maintainers on that GPU. Currently only the R9700 (`gfx1201`). |
| **Experimental / community-tested** | Supported by upstream `amdgpu` in principle, not verified by the maintainers. |

## Boundaries

- `bin/macrdna`, `macrdna-stat`, and `libmacrdna_metal` never link GPL kernel code; they use the socket. Only `macrdnad`, `macrdna-probe`, and the DRM transport objects built against `mac_linuxgpu` carry that boundary.
- Firmware is external data, not linked code.
- The CLI is a platform tool. It has no inference engine, chat UI, or model manager.
- Recipes depend on the SDK; the SDK never depends on recipes.

## Environment variables

`MACRDNA_HOME`, `MACRDNA_SOCKET` (`/tmp/macrdnad.sock`), `MACRDNA_LOCK_PATH`, `MACRDNA_DEVICE`, `MACRDNA_FW_DIR`, `MACRDNA_POWER_CONFIG`, `MACRDNA_GPU_STATE_DIR`, `MACRDNA_TINYGPU_APP`, `MACRDNA_HIP_LIB`, `MACRDNA_HSA_LIB`, `MACRDNA_ROCM_PATH`, `MACRDNA_OFFLOAD_ARCH`, `MACRDNA_APP_SRC_DIR`, `MACRDNA_DISPLAY`, `MACRDNA_NOREPLY_CS`, `MACRDNA_ALLOW_FULL_RESET`, `MACRDNA_WSI_STATS_SHM`, `MACRDNA_CROSSOVER_APP`, `MACRDNA_BENCH_BASE`, `RADV_MACRDNA_MIRROR`. Defaults are in [docs/CLI.md](docs/CLI.md).

## Non-goals

No custom DriverKit extension, no SIP changes, no `rocBLAS`/`hipBLAS` shim or `ggml-hip` backend in this release.
