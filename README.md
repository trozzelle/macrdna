# macrdna

[![CI](https://github.com/trozzelle/macrdna/actions/workflows/ci.yml/badge.svg)](https://github.com/trozzelle/macrdna/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)
![Platform: macOS 15+ Apple Silicon](https://img.shields.io/badge/platform-macOS%2015%2B%20%7C%20Apple%20Silicon-black.svg)
![SIP: Enabled](https://img.shields.io/badge/SIP-enabled-brightgreen.svg)

**A userspace AMD RDNA GPU driver and SDK for Apple Silicon Macs over Thunderbolt, with System Integrity Protection enabled.**

macrdna runs the upstream Linux `amdgpu` and `amdkfd` drivers in a macOS userspace daemon (`macrdnad`) on top of the stock, Apple-signed `TinyGPU.app` DriverKit extension. No kernel extension, no patched DriverKit extension, and no SIP changes. On top of the daemon it ships a relocatable SDK: Mesa RADV Vulkan (with optional universal `arm64` + `x86_64` builds for Rosetta 2 Wine/CrossOver) with zero-copy Metal WSI and optional direct display scanout/desktop mirroring, native HIP 7 with a local `hipcc`, HSA, a Linux DRM/KFD client transport, and a zero-copy Metal ↔ AMD memory fabric. See [Acknowledgments](#acknowledgments) for the upstream projects and libraries macrdna builds on.

[Hardware support](#hardware-support) · [Install](#install) · [Quick start](#quick-start) · [SDK](#sdk-quickstart) · [Opt-in apps](#opt-in-app-recipes) · [Documentation](#documentation) · [Acknowledgments](#acknowledgments)

---

## Hardware support

| GPU | PCI ID / target | Status |
| --- | --- | --- |
| AMD Radeon AI PRO R9700 (Navi 48) over Thunderbolt 5 | `1002:7551` / `gfx1201` | **Hardware-verified** |
| Other RDNA 4 boards (`gfx1200`, other `gfx1201` boards) | `1002:XXXX` | Experimental / community-tested |
| RDNA 3 boards (`gfx1100`, `gfx1101`, `gfx1102`) | `1002:XXXX` | Experimental / community-tested |

The R9700 is the only GPU the maintainers have verified end to end. Other RDNA 3 and RDNA 4 GPUs that upstream Linux `amdgpu` supports are expected to initialize, but they are untested here: run `macrdna runtime install firmware-all` to fetch the full firmware set, select the card with `--device pci:1002:XXXX`, and report what you see. `macrdnad` reads the live PCI ID, `gfx` target, memory sizes, and power limits from the driver instead of assuming R9700 constants, and it degrades to read-only sensors when a VBIOS does not expose OverDrive controls.

macrdna only ever opens AMD (`0x1002`) devices. If other PCI GPUs are attached through `TinyGPU.app` (for example an NVIDIA card), `macrdna doctor` lists them and `macrdnad` never resets or maps them. See [docs/HARDWARE.md](docs/HARDWARE.md).

## Architecture

```text
  llama.cpp / stable-diffusion.cpp      HIP 7 apps / downstream SDK users       HSA / loom-serve
        │ Vulkan ICD                          │ libamdhip64 · libmacrdna_metal         │ libhsa-runtime64
        ▼                                     ▼                                        ▼
  ┌────────────────────────────────────────────────────────────────────────────────────────┐
  │ SDK prefix (~/.local/macrdna): libvulkan_radeon · libamdhip64 · libhsa-runtime64 ·      │
  │ libmlg_drm / libdrm_mlg · libmacrdna_metal · pkg-config · macrdnaConfig.cmake           │
  └──────────────────────────────────────────┬─────────────────────────────────────────────┘
                                             │ Unix socket (/tmp/macrdnad.sock, 0600) · Wire v2
                                             ▼
  ┌────────────────────────────────────────────────────────────────────────────────────────┐
  │ macrdnad — userspace amdgpu + amdkfd (unmodified mac_linuxgpu), DART slab pool,         │
  │ IH-ring poller, BAR fault trap, power/OverDrive control                                 │
  └──────────────────────────────────────────┬─────────────────────────────────────────────┘
                                             │ private Unix socket
                                             ▼
                      TinyGPU.app (stock Apple-signed .dext, SIP enabled)
                                             │ PCIe over Thunderbolt
                                             ▼
                                        AMD RDNA GPU
```

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for the daemon, wire protocol, and memory model.

## Install

Requires an Apple Silicon Mac on **macOS 15.0 or newer** with **SIP enabled**.

**macOS Installer (`.pkg`)** *(Apple Silicon, macOS 15.0+)*:

Download `macrdna-<version>-macos-arm64.pkg` from the [latest GitHub Release](https://github.com/trozzelle/macrdna/releases/latest) and double-click it. It installs into `/opt/macrdna`, adds `/etc/paths.d/macrdna`, and registers system Vulkan ICD, `pkg-config`, CMake, and `/Library/Application Support/macrdna/sdk.json` discovery metadata.

**Homebrew:**

```sh
brew install trozzelle/tap/macrdna
macrdna setup
```

Homebrew installs into its `libexec`, links `macrdna` / `macrdna-stat` / `macrdna-hipcc`, and registers the Vulkan ICD, `pkg-config`, and CMake files in the Homebrew prefix; `macrdna setup` then installs stock `TinyGPU.app`, guides DriverKit approval, writes `~/.config/macrdna/sdk.json`, and configures `macrdnad`.

**Prebuilt release script** (no admin password, installs into `~/.local/macrdna`):

```sh
curl -fsSL https://github.com/trozzelle/macrdna/releases/latest/download/install.sh | sh
```

This downloads the release archive, verifies it against `SHA256SUMS`, installs into `~/.local/macrdna`, links `~/.local/bin/macrdna`, and registers `~/.config/macrdna/sdk.json` and user Vulkan ICD auto-discovery. Re-running it upgrades the prefix in place and keeps installed recipe apps (`apps/`); it refuses to replace a directory that is not a macrdna installation (a source checkout, your home directory, or a system directory). Pass `sh -s -- --prefix /path --version 0.3.2` to customize, `--no-register` to skip discovery registration, or `--dry-run` to preview.

<details>
<summary>Manual tarball install &amp; checksum verification</summary>

```sh
VERSION="0.3.2"
curl -fSLO "https://github.com/trozzelle/macrdna/releases/download/v${VERSION}/macrdna-${VERSION}-macos-arm64.tar.gz"
curl -fSLO "https://github.com/trozzelle/macrdna/releases/download/v${VERSION}/SHA256SUMS"
shasum -a 256 -c SHA256SUMS --ignore-missing

mkdir -p ~/.local/macrdna ~/.local/bin
tar -xzf "macrdna-${VERSION}-macos-arm64.tar.gz" --strip-components=1 -C ~/.local/macrdna
ln -sfn ~/.local/macrdna/bin/macrdna ~/.local/bin/macrdna
```

</details>

**From source:**

```sh
./install.sh            # core + Metal fabric + RADV Vulkan + HIP 7 + HSA (installs prerequisites)
./install.sh --dry-run  # preview prerequisites and steps
```

Source install options: `--prefix <dir>`, `--no-deps`, `--no-hip`, `--no-radv`, `--radv-universal`, `--no-hsa`, `--no-symlink`, `--no-register`. The installer downloads the pinned `TinyGPU.app`, verifies its SHA-256 and Apple signature (`TeamIdentifier=9YG3G8543N`), stages a relocatable prefix whose Mach-O load paths are checked with `otool -L`, and registers `~/.config/macrdna/sdk.json` and user Vulkan ICD auto-discovery.

> Official GitHub Release `.pkg` installers and release tarballs are Developer ID signed and Apple notarized. Installing via `install.sh` (`curl`) or Homebrew avoids macOS browser quarantine; if you download an unsigned or custom-built tarball through a browser, clear quarantine with `xattr -dr com.apple.quarantine ~/.local/macrdna`.

### Uninstall

For macOS `.pkg` and `install.sh` installs:

```sh
macrdna uninstall          # stops com.macrdna.macrdnad, removes installed prefix (and .pkg receipt / paths.d)
macrdna uninstall --purge  # also removes ~/.config/macrdna, ~/.cache/macrdna, and ~/Library/Logs/macrdna
```

For Homebrew installs:

```sh
macrdna service uninstall
macrdna sdk unregister
brew uninstall macrdna
```

`TinyGPU.app` is a system DriverKit extension and is never removed automatically. To remove it as well, disable **TinyGPU** in **System Settings → General → Login Items & Extensions → Driver Extensions**, quit `TinyGPU`, and move `/Applications/TinyGPU.app` to the Trash.

## Quick start

```sh
macrdna setup                     # guided: installs TinyGPU.app, guides DriverKit approval, starts macrdnad
macrdna status                    # temperatures, power, fan, clocks, VRAM/GTT, clients
```

Or run the individual steps manually: `macrdna runtime install tinygpu`, `macrdna doctor`, and `macrdna daemon` (or `macrdna service install`).

Smoke test the Vulkan and HIP stacks (Vulkan apps automatically discover the AMD GPU after install/setup; use `macrdna exec vulkan` to isolate RADV from MoltenVK):

```sh
vulkaninfo --summary
macrdna exec vulkan -- vulkaninfo --summary
macrdna exec hip -- "$(macrdna sdk prefix)/libexec/macrdna/hrx-info"
```

Never kill the `TinyGPU.app` DriverKit process directly. Restarting `macrdnad` is always safe. Raising the power cap or lowering fan curves (`macrdna power`) increases heat and PSU load: check your enclosure first.

## SDK quickstart

The SDK prefix is relocatable and consumed through `pkg-config`, CMake, or plain flags.

```sh
eval "$(macrdna sdk env)"      # MACRDNA_HOME, MACRDNA_SOCKET, PKG_CONFIG_PATH, CMAKE_PREFIX_PATH, VK_ICD_FILENAMES, ROCM_PATH, MACRDNA_HIP_LIB, MACRDNA_HSA_LIB
cc demo.c $(pkg-config --cflags --libs macrdna-metal macrdna-drm) -o demo
```

```cmake
find_package(macrdna REQUIRED)
target_link_libraries(demo PRIVATE macrdna::metal macrdna::drm)   # also macrdna::hip, macrdna::hsa when installed
```

Compile a HIP kernel for the GPU on the bus without Docker or Linux:

```sh
macrdna hipcc --genco -o kernel.hsaco kernel.hip   # target ISA resolved from $MACRDNA_OFFLOAD_ARCH or the live macrdnad
macrdna exec hip -- ./your-hip-app
```

Details: [docs/SDK.md](docs/SDK.md).

## Opt-in app recipes

Recipes build third-party applications against the installed SDK only. They are never built by `make` or `./install.sh`, keep their source checkouts under `~/.cache/macrdna/src/<app>`, and install into `<prefix>/apps/<app>/`, so removing one leaves the SDK untouched.

| Recipe | Upstream | Runs on |
| --- | --- | --- |
| `llama` | `llama.cpp` (pinned) with the staged-inputs patch | Vulkan on the AMD GPU (`-dev Vulkan0`) or Apple + AMD layer split in one process (`-dev Vulkan0,MTL0`) |
| `sd` | `stable-diffusion.cpp` (pinned) | Vulkan on the AMD GPU |
| `loom` | `ROCm/hrx-system` `loom-serve` + `amdf-info` (pinned) | `libamdf` over `libmlg_drm` (DRM/KFD transport) |
| `gaming` | `DXVK` v2.6.1 + `vkd3d-proton` v2.14.1 (pinned) | CrossOver / Wine (`arm64` WoW64 & Rosetta 2 `x86_64`) over universal Mesa RADV + Metal WSI or direct display scanout |

```sh
macrdna app install llama
macrdna app bench llama --model model.gguf
macrdna app serve llama --model model.gguf
macrdna gaming install                                # DXVK + vkd3d-proton + CrossOver bottle/bench tools
macrdna gaming bottle enable Steam                    # configure a CrossOver bottle for the AMD GPU
macrdna app list
macrdna app remove llama
```

Details: [docs/RECIPES.md](docs/RECIPES.md) and [recipes/gaming/README.md](recipes/gaming/README.md).

## Documentation

| Document | Contents |
| --- | --- |
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | Daemon, transports, wire protocol, memory and interrupt model |
| [docs/CLI.md](docs/CLI.md) | `macrdna`, `macrdnad`, `macrdna-stat`, `macrdna-hipcc` reference |
| [docs/SDK.md](docs/SDK.md) | Prefix layout, `pkg-config`, CMake, HIP, Vulkan, Metal fabric |
| [docs/HARDWARE.md](docs/HARDWARE.md) | Supported GPUs, Thunderbolt notes, `TinyGPU.app`, power and safety |
| [docs/RECIPES.md](docs/RECIPES.md) | `llama`, `sd`, `loom`, and `gaming` recipe contracts |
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
