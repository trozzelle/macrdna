# SDK Guide

The macrdna SDK is the installed prefix (default `~/.local/macrdna`, override with `MACRDNA_HOME`). It is relocatable: every Mach-O in it resolves its libraries through `@rpath`, `@loader_path`, or `@executable_path`, and the generated `pkg-config` and CMake files locate themselves instead of embedding paths. Move or copy the directory and it keeps working.

## Prefix layout

```text
<prefix>/
├── bin/                        macrdna · macrdna-stat · macrdna-hipcc
├── libexec/macrdna/            macrdnad · macrdna-probe · hrx-info · recipes/
├── lib/
│   ├── libmlg_drm.dylib        DRM/KFD client transport
│   ├── libdrm_mlg.dylib        libdrm + libdrm_amdgpu shim
│   ├── libmacrdna_metal.dylib  zero-copy Metal <-> AMD fabric
│   ├── libamdhip64.dylib       native HIP 7 runtime            (when hip is installed)
│   ├── libhsa-runtime64.dylib  native HSA runtime              (when hsa is installed)
│   ├── libvulkan_radeon.dylib  Mesa RADV Vulkan ICD            (when radv is installed)
│   ├── pkgconfig/              macrdna-metal.pc · macrdna-drm.pc · macrdna-hip.pc · macrdna-hsa.pc
│   └── cmake/macrdna/macrdnaConfig.cmake
├── include/macrdna/            wire.h · metal.h · metal_ring.h · metal_hip.h · metal_hsa.h · mlg_ext.h
├── apps/<app>/bin/            opt-in recipe binaries (llama, sd, loom)
└── share/
    ├── vulkan/icd.d/radeon_icd.json
    └── macrdna/                VERSION · install.json · licenses/ · firmware/amdgpu/ · rocm-sysroot/
```

Prebuilt releases and default `./install.sh` source builds stage RADV, HIP 7, and HSA (`--no-radv`, `--no-hip`, `--no-hsa` skip individual runtimes). The `.pc` files for runtimes that are not installed are not generated.

Every SDK consumer except `macrdna-stat`, `macrdna-hipcc`, and the static helpers needs a running `macrdnad`: start it with `macrdna daemon` or `macrdna service install`.

## Environment

```sh
eval "$(macrdna sdk env)"
```

exports `MACRDNA_HOME`, `PKG_CONFIG_PATH`, `CMAKE_PREFIX_PATH`, `VK_ICD_FILENAMES`, `ROCM_PATH`, and `MACRDNA_SOCKET` for the current prefix. `macrdna sdk prefix` prints just the prefix. Values you already exported for the same variables are the ones to keep in mind when mixing prefixes.

## pkg-config

| Module | Provides |
| --- | --- |
| `macrdna-metal` | `libmacrdna_metal`, `-framework Metal -framework Foundation`, `include/macrdna` |
| `macrdna-drm` | `libdrm_mlg` and `libmlg_drm`, `include/libdrm`, `include/macrdna` |
| `macrdna-hip` | `libamdhip64` and the ROCm 7.0 headers from the sysroot |
| `macrdna-hsa` | `libhsa-runtime64` |

```sh
export PKG_CONFIG_PATH="$(macrdna sdk prefix)/lib/pkgconfig:$PKG_CONFIG_PATH"
cc demo.c $(pkg-config --cflags --libs macrdna-metal macrdna-drm) -o demo
```

Each module embeds `-Wl,-rpath` for the prefix's `lib/`, so the built program runs without `DYLD_LIBRARY_PATH`.

## CMake

```cmake
cmake_minimum_required(VERSION 3.20)
project(demo C)
find_package(macrdna REQUIRED)
add_executable(demo demo.c)
target_link_libraries(demo PRIVATE macrdna::metal macrdna::drm)
```

```sh
cmake -S . -B build -DCMAKE_PREFIX_PATH="$(macrdna sdk prefix)"
```

Imported targets: `macrdna::metal`, `macrdna::drm`, and, when installed, `macrdna::hip` and `macrdna::hsa`. The package also sets `MACRDNA_PREFIX`, `MACRDNA_VERSION`, `MACRDNA_INCLUDE_DIR`, `MACRDNA_LIB_DIR`, `MACRDNA_VK_ICD_FILENAME`, and `MACRDNA_ROCM_PATH` (the last two only when present).

## Wire client (`macrdna/wire.h`)

`wire.h` defines Wire v2: framing, operation codes, the telemetry struct, and a small client API for the daemon socket. It has no dependency on the driver sources, so any tool can talk to `macrdnad` directly. `macrdna-stat` is a complete reference client. The default socket is `/tmp/macrdnad.sock` (`MACRDNA_SOCKET`).

## DRM/KFD transport (`macrdna-drm`)

`libmlg_drm` presents Linux DRM and KFD file semantics (`open`, `ioctl`, `mmap`, sysfs topology) over the daemon, and `libdrm_mlg` provides `libdrm` and `libdrm_amdgpu` entry points on top of it. `macrdna/mlg_ext.h` adds placed `MAP_FIXED` mappings into a caller's `PROT_NONE` reservation (for GTT buffers, doorbells, and HDP flush pages) and materialization of the daemon's KFD sysfs tree into a temporary directory. Mesa RADV and `libamdf` are built on this layer. Driver mappings are made in 16 KiB pages, also by an `x86_64` client under Rosetta 2: lengths round up to 16 KiB, unplaced mappings start on a 16 KiB boundary, and a `MAP_FIXED` address must be 16 KiB aligned. BAR windows are mapped on `arm64` only; an `x86_64` client gets `EOPNOTSUPP`.

## Vulkan

```sh
macrdna exec vulkan -- vulkaninfo --summary
```

`macrdna exec vulkan` points the Vulkan loader at the RADV ICD only (`VK_DRIVER_FILES` and `VK_ICD_FILENAMES`), so MoltenVK is not used, and sets `MACRDNA_SOCKET`. To do the same by hand:

```sh
export VK_DRIVER_FILES="$(macrdna sdk prefix)/share/vulkan/icd.d/radeon_icd.json"
export VK_ICD_FILENAMES="$VK_DRIVER_FILES"
```

Compute and offscreen rendering are supported; there is no display scanout.

## HIP 7 and `hipcc`

`libamdhip64.dylib` is a native macOS HIP 7 runtime. Applications either link `macrdna::hip` or `dlopen` the library (`MACRDNA_HIP_LIB` points at it). Device code is compiled to HSACO objects by `macrdna-hipcc`:

```sh
macrdna hipcc --genco -o kernel.hsaco kernel.hip                # ISA from $MACRDNA_OFFLOAD_ARCH or the live macrdnad
macrdna hipcc --genco --offload-arch=gfx1100 -o k.hsaco k.hip   # explicit target, no daemon needed
macrdna exec hip -- ./your-hip-app
```

Requirements: Homebrew `llvm@22` and `lld@22` (or `llvm` and `lld`) for the AMDGPU backend, and the ROCm 7.0 header and bitcode sysroot staged under `share/macrdna/rocm-sysroot`. `hrx-info` (`libexec/macrdna/hrx-info`) prints the runtime's view of the device and is the quickest end-to-end check.

There is no `rocBLAS`/`hipBLAS` layer and no `ggml-hip` backend in this release.

## HSA

`libhsa-runtime64.dylib` (included by default in prebuilt releases and `./install.sh`, or built on demand with `macrdna runtime install hsa`) implements the HSA runtime over the daemon's compute path. Link `macrdna::hsa` or `pkg-config macrdna-hsa`.

## Metal fabric (`macrdna-metal`)

`libmacrdna_metal` turns memory shared with the AMD GPU into Metal buffers without copying. It is pure C11 with no compile-time dependency on HIP, HSA, or Objective-C.

- **Context:** `macrdna_metal_ctx_create` / `macrdna_metal_ctx_destroy`, `macrdna_metal_get_device_info`.
- **Wrap:** `macrdna_metal_buf_wrap` takes a 16 KiB-aligned host mapping, its AMD GPU virtual address, and a size that is a non-zero multiple of 16 KiB, and returns an `MTLBuffer` backed by `newBufferWithBytesNoCopy:`. By default it fails with `-EXDEV` if Metal cannot make a single-mapping zero-copy buffer; `MACRDNA_METAL_FLAG_ALLOW_STAGED` permits a staged fallback and `MACRDNA_METAL_FLAG_FORCE_STAGED` forces it for A/B comparisons.
- **Coherence:** `macrdna_metal_buf_sync_to_r9700` and `macrdna_metal_buf_sync_to_metal` issue the barrier (and the copies for staged buffers). `r9700_gpuva` in `struct macrdna_metal_buf_info` is the AMD GPU virtual address regardless of the card model.
- **Ring:** `macrdna_metal_ring_*` (`metal_ring.h`) is an N-slot (up to 16) FIFO for handing slots between the GPUs, with explicit publish and acquire barriers.
- **Adapters:** `macrdna/metal_hip.h` and `macrdna/metal_hsa.h` are header-only adapters that allocate host-mapped GPU memory through function pointers (so no ROCm headers are needed) and wrap it into a Metal buffer, rolling everything back on error.
- **Compute helpers:** `macrdna_metal_pipeline_compile_msl` and `macrdna_metal_dispatch_1d` compile and dispatch simple Metal Shading Language kernels.

Teardown order matters: destroy rings first, then buffers (`macrdna_metal_buf_destroy` returns `-EBUSY` while a ring holds one), then the context.

```c
#include <macrdna/metal.h>
#include <macrdna/metal_hip.h>

macrdna_metal_ctx_t *ctx;
macrdna_metal_buf_t *buf;
struct macrdna_metal_hip_fns fns = { /* hipHostMalloc, hipHostGetDevicePointer, hipHostFree */ };

macrdna_metal_ctx_create(&ctx);
macrdna_metal_hip_alloc(ctx, &fns, 1u << 20, 0, &buf);
/* ... write on one GPU, macrdna_metal_buf_sync_to_metal(buf, 0, n), read on the other ... */
macrdna_metal_buf_destroy(buf);
macrdna_metal_ctx_destroy(ctx);
```

## Compatibility

The SDK targets macOS 15.0 or newer on Apple Silicon. Libraries use the `macrdna_` / `MACRDNA_` prefix for public symbols. The Wire v2 framing and the 376-byte telemetry layout are stable within this major version.
