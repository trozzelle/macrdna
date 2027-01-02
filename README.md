# macrdna

[![CI](https://github.com/trozzelle/macrdna/actions/workflows/ci.yml/badge.svg)](https://github.com/trozzelle/macrdna/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)
![Platform: macOS 15+ Apple Silicon](https://img.shields.io/badge/platform-macOS%2015%2B%20%7C%20Apple%20Silicon-black.svg)
![SIP: Enabled](https://img.shields.io/badge/SIP-enabled-brightgreen.svg)

**A SIP-enabled AMD RDNA eGPU driver and SDK for Apple Silicon Macs, for local AI inference and gaming over Thunderbolt.**

Plug an AMD RDNA desktop card into a Thunderbolt eGPU enclosure and use it from macOS with System Integrity Protection left on. `macrdna` runs the upstream Linux `amdgpu` and `amdkfd` drivers inside a userspace daemon (`macrdnad`) on top of the stock, Apple-signed `TinyGPU.app` DriverKit extension. No kernel extension, no custom DriverKit signing, and no SIP changes.

[What you can run](#what-you-can-run) · [Benchmarks](#benchmarks) · [Hardware support](#hardware-support) · [Architecture](#architecture) · [Install](#install) · [Quick start](#quick-start) · [SDK](#sdk) · [Documentation](#documentation) · [Acknowledgments](#acknowledgments)

---

## What you can run

### AI inference and compute

Run `llama.cpp` on the AMD eGPU (`-dev Vulkan0`) or split layers across the AMD card and Apple Silicon in one process (`-dev Vulkan0,MTL0`). `macrdna` also ships opt-in recipes for `stable-diffusion.cpp` and `loom-serve`, native HIP 7 with a local `macrdna hipcc` compiler (no Docker or Linux required), HSA, Mesa RADV Vulkan 1.4, and a zero-copy Metal ↔ AMD memory fabric (`libmacrdna_metal`).

```sh
macrdna app install llama
macrdna app serve llama --model model.gguf
macrdna hipcc --genco -o kernel.hsaco kernel.hip
```

### Gaming

Run Direct3D 8–12 and Vulkan games through CrossOver or Wine on Mesa RADV with DXVK and vkd3d-proton. Default installs cover native `arm64` WoW64 bottles; Rosetta 2 `x86_64` bottles require an opt-in universal RADV build (`./install.sh --radv-universal` or `macrdna runtime install radv --universal`; see [docs/RECIPES.md](docs/RECIPES.md)). Games present zero-copy to your Mac display through a Metal WSI, or scan out directly to a monitor plugged into the AMD eGPU (`--display`).

```sh
macrdna service install --gaming   # add --display for direct eGPU monitor output
macrdna gaming install
macrdna gaming bottle enable Steam
```

## Benchmarks

![Satisfactory running on macOS over an AMD Radeon AI PRO R9700 Thunderbolt eGPU via Direct3D 12, vkd3d-proton, Mesa RADV, and Metal WSI](docs/images/satisfactory-r9700-dx12.jpg)

*Satisfactory* running in a macOS window over Thunderbolt 5 on an **AMD Radeon AI PRO R9700** (`1002:7551`, `gfx1201`), presented to the Mac display through Metal WSI (`1280×800`, 100% render scale, 3-repeat median across three factory viewpoints, with opt-in VRAM mirroring enabled via `RADV_MACRDNA_MIRROR=1`):

| API | Stack | Start | Left | Right |
| --- | --- | ---: | ---: | ---: |
| **Vulkan** | Native Mesa RADV | 59.6 FPS (20.3 ms p95) | 66.4 FPS (17.4 ms p95) | 91.7 FPS (12.0 ms p95) |
| **Direct3D 12** | vkd3d-proton → RADV | 47.9 FPS (23.0 ms p95) | 51.8 FPS (21.3 ms p95) | 68.0 FPS (16.1 ms p95) |
| **Direct3D 11** | DXVK → RADV | 46.4 FPS (24.0 ms p95) | 50.1 FPS (22.6 ms p95) | 69.0 FPS (15.8 ms p95) |

On the same R9700 eGPU and Apple Silicon host, `llama.cpp`'s `test-backend-ops` passes on `Vulkan0` (`ADD` 103/103, `MUL_MAT` 1,132/1,132) alongside `MTL0` in the same binary, and the zero-copy Metal ↔ AMD ring sustains up to 2.60 GB/s over Thunderbolt 5.

## Hardware support

| GPU | PCI ID / target | Status |
| --- | --- | --- |
| AMD Radeon AI PRO R9700 (Navi 48) over Thunderbolt 5 | `1002:7551` / `gfx1201` | **Hardware-verified** |
| Other RDNA 4 boards (`gfx1200`, other `gfx1201` boards) | `1002:XXXX` | Experimental / community-tested |
| RDNA 3 boards (`gfx1100`, `gfx1101`, `gfx1102`) | `1002:XXXX` | Experimental / community-tested |

The R9700 is the only GPU verified end to end by the maintainers. Other RDNA 3 and RDNA 4 cards supported by upstream Linux `amdgpu` should initialize after running `macrdna runtime install firmware-all` and selecting the card with `--device pci:1002:XXXX`. `macrdnad` reads the live PCI ID, `gfx` target, VRAM size, and power limits from the driver, and only ever opens AMD (`0x1002`) devices so other attached eGPUs are left untouched. See [docs/HARDWARE.md](docs/HARDWARE.md).

## Architecture

```text
   Inference (llama.cpp · sd · HIP/HSA)       Gaming (CrossOver · Wine · Vulkan)
     │ RADV · libamdhip64 · libhsa-runtime64     │ DXVK / vkd3d-proton · RADV + Metal WSI
     ▼                                           ▼
  ┌──────────────────────────────────────────────────────────────────────────────────────┐
  │ SDK prefix: libvulkan_radeon · libmacrdna_wsi_metal · libamdhip64 · libhsa-runtime64 │
  │             libdrm_mlg · libmacrdna_metal · macrdna-hipcc · pkg-config · CMake       │
  └──────────────────────────────────────────┬───────────────────────────────────────────┘
                                             │ Unix socket (/tmp/macrdnad.sock, 0600) · Wire v2
                                             ▼
  ┌──────────────────────────────────────────────────────────────────────────────────────┐
  │ macrdnad: userspace amdgpu + amdkfd (mac_linuxgpu), DART slab pool,                  │
  │           IH-ring poller, BAR fault trap, direct display scanout, OverDrive control  │
  └──────────────────────────────────────────┬───────────────────────────────────────────┘
                                             │ private Unix socket
                                             ▼
                      TinyGPU.app (stock Apple-signed .dext, SIP enabled)
                                             │ PCIe over Thunderbolt
                                             ▼
                                     AMD RDNA eGPU
```

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for the daemon, Wire v2 protocol, and memory model.

## Install

Requires an Apple Silicon Mac on **macOS 15.0 or newer** with **SIP enabled** and an AMD RDNA GPU in a Thunderbolt eGPU enclosure.

**macOS Installer (`.pkg`)** *(Developer ID signed and notarized)*: download `macrdna-<version>-macos-arm64.pkg` from the [latest GitHub Release](https://github.com/trozzelle/macrdna/releases/latest) and open it. It installs into `/opt/macrdna` and registers Vulkan, `pkg-config`, and CMake discovery.

**Homebrew:**

```sh
brew install trozzelle/tap/macrdna
macrdna setup
```

**Release script** *(no admin password, installs into `~/.local/macrdna`)*:

```sh
curl -fsSL https://github.com/trozzelle/macrdna/releases/latest/download/install.sh | sh
```

<details>
<summary>Build from source, manual tarball, and uninstall</summary>

From a source checkout:

```sh
./install.sh                  # core + Metal fabric + RADV Vulkan + HIP 7 + HSA
./install.sh --radv-universal # include x86_64 slices for Rosetta 2 games
./install.sh --dry-run
```

If you download an unsigned or custom-built tarball through a browser, clear quarantine with `xattr -dr com.apple.quarantine ~/.local/macrdna`.

To uninstall `.pkg` or script installs:

```sh
macrdna uninstall          # stops macrdnad and removes the installed prefix
macrdna uninstall --purge  # also removes config, caches, and logs
```

For Homebrew: `macrdna service uninstall && macrdna sdk unregister && brew uninstall macrdna`. `TinyGPU.app` is a system DriverKit extension and is never removed automatically; disable **TinyGPU** in **System Settings → General → Login Items & Extensions → Driver Extensions** before trashing `/Applications/TinyGPU.app`.

</details>

## Quick start

```sh
macrdna setup                                                   # installs TinyGPU.app, guides approval, starts macrdnad
macrdna status                                                  # temperatures, power, fan, clocks, VRAM/GTT
vulkaninfo --summary                                            # confirms RADV Vulkan auto-discovery
macrdna exec hip -- "$(macrdna sdk prefix)/libexec/macrdna/hrx-info"
```

Never kill the `TinyGPU.app` DriverKit process directly (`IOPCIFamily` panic risk). Restarting `macrdnad` is always safe. Check your enclosure PSU and thermals before raising power caps with `macrdna power`.

## SDK

`macrdna` installs a relocatable SDK prefix consumable through `pkg-config`, CMake, or plain compiler flags, including Mesa RADV (`libvulkan_radeon`), HIP 7 (`libamdhip64`), HSA (`libhsa-runtime64`), Linux DRM/KFD transport (`libdrm_mlg`), and the zero-copy Metal fabric (`libmacrdna_metal`).

```sh
eval "$(macrdna sdk env)"
cc demo.c $(pkg-config --cflags --libs macrdna-metal macrdna-drm) -o demo
```

```cmake
find_package(macrdna REQUIRED)
target_link_libraries(demo PRIVATE macrdna::metal macrdna::drm) # also macrdna::hip, macrdna::hsa
```

Details: [docs/SDK.md](docs/SDK.md) and [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Documentation

| Document | Contents |
| --- | --- |
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | Daemon, transports, Wire v2 protocol, memory and interrupt model |
| [docs/CLI.md](docs/CLI.md) | `macrdna`, `macrdnad`, `macrdna-stat`, `macrdna-hipcc` reference |
| [docs/SDK.md](docs/SDK.md) | Prefix layout, `pkg-config`, CMake, HIP, Vulkan, Metal fabric |
| [docs/HARDWARE.md](docs/HARDWARE.md) | Supported GPUs, Thunderbolt eGPU notes, `TinyGPU.app`, power and safety |
| [docs/RECIPES.md](docs/RECIPES.md) | Opt-in `llama`, `sd`, `loom`, and `gaming` recipes (plus [recipes/gaming/README.md](recipes/gaming/README.md)) |
| [docs/adr/](docs/adr/) | Architectural Decision Records (Wire v2, device selection, recipe isolation) |
| [CONTRIBUTING.md](CONTRIBUTING.md) · [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md) · [SECURITY.md](SECURITY.md) · [CHANGELOG.md](CHANGELOG.md) | Project policies, governance, and history |

## License

macrdna's own source is MIT-licensed ([LICENSE](LICENSE)). Prebuilt `macrdnad` binaries combine GPL-2.0-only Linux kernel code, and the SDK bundles Apache-2.0 WITH LLVM-exception, MIT Mesa RADV, NCSA, and redistributable AMD firmware components. See [LICENSES/THIRD_PARTY_LICENSES.md](LICENSES/THIRD_PARTY_LICENSES.md).

## Acknowledgments

macrdna builds on these projects:

- **[TinyGPU](https://github.com/tinygrad/tinygpu_releases)** from [tinygrad](https://github.com/tinygrad/tinygrad): the unmodified, Apple-signed PCIDriverKit extension (`TinyGPU.app`) that gives `macrdnad` PCIe access over Thunderbolt with SIP enabled.
- **[mac_linuxgpu](https://github.com/lemonade-sdk/mac_linuxgpu)** by Geramy Loveless (`lemonade-sdk`): the unmodified userspace host library that builds upstream Linux `amdgpu` and `amdkfd` on macOS, along with its ROCR/HSA runtime sources and Apple Silicon RADV patches.
- **[Linux `amdgpu` / `amdkfd`](https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git)** and **[`linux-firmware`](https://gitlab.com/kernel-firmware/linux-firmware)**: the upstream kernel GPU driver compiled into `macrdnad` and the AMD microcode firmware loaded at runtime.
- **[ROCm `hrx-system`](https://github.com/ROCm/hrx-system)** and **[ROCm](https://github.com/ROCm)** (`hip-dev`, `rocm-device-libs`): the `libamdf` / `libhrx` (`libamdhip64`) HIP 7 runtime, `hrx-info`, `loom-serve`, and the HIP headers and device bitcode used by `macrdna hipcc`.
- **[Mesa RADV](https://mesa3d.org)** ([GitLab](https://gitlab.freedesktop.org/mesa/mesa)): the open-source AMD Vulkan driver (`libvulkan_radeon`), built for macOS over `macrdna`'s DRM transport.
