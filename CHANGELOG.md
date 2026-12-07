# Changelog

All notable changes to macrdna are documented here. The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and the project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [0.1.0] - 2026-12-07

Initial public release.

### Added
- **`macrdnad` userspace driver daemon:** upstream Linux `amdgpu` and `amdkfd` (unmodified `mac_linuxgpu`) on the stock Apple-signed `TinyGPU.app` with SIP enabled. Wire v2 over a `0600` Unix socket with same-UID peer checks, single-GPU lockfile, growable DART slab pool, ARM64 BAR fault trap, userspace interrupt-ring poller, SMU power cap and OverDrive fan/acoustic control with persistent `power.json`.
- **AMD-safe multi-device selection:** `--device auto|index:N|pci:1002:XXXX` (`MACRDNA_DEVICE`); device scan uses read-only config reads and never resets non-AMD devices.
- **Live GPU identity:** telemetry carries the `gfx` target; `macrdna-stat --gfx-target` and `macrdna-hipcc` use it for the default device ISA.
- **SDK prefix:** `libmlg_drm`, `libdrm_mlg`, `libmacrdna_metal`, native HIP 7 (`libamdhip64`), native HSA (`libhsa-runtime64`), and Mesa RADV Vulkan bundled by default; public headers under `include/macrdna/`; relocatable `pkg-config` modules and `macrdnaConfig.cmake`.
- **Zero-copy Metal fabric:** `libmacrdna_metal` wraps DMA slabs as `MTLBuffer`s with an N-slot cross-GPU ring and HIP/HSA adapters.
- **`macrdna` CLI:** `daemon`, `status`, `doctor`, `power`, `service`, `logs`, `gpu`, `runtime`, `hipcc`, `exec`, `sdk`, `app`, `version`.
- **Opt-in recipes:** `llama` (Vulkan, plus Apple + AMD split), `sd`, and `loom`, installed under `<prefix>/apps/`.
- **Firmware & licensing:** external `amdgpu` firmware loading (`macrdna runtime install firmware-all` for full pinned RDNA 3/4 set) and full third-party license notices (`GPL-2.0-only`, `Apache-2.0 WITH LLVM-exception`, `Mesa MIT`, `NCSA`, `LICENSE.amdgpu`) staged into `share/macrdna/licenses/`.
- **Installers, CI, and release pipeline:** `./install.sh` (verifies `TinyGPU.app` by SHA-256 and `TeamIdentifier=9YG3G8543N`), checksum-verified release installer, automated macOS `arm64` GitHub Actions release workflow (Developer ID signing, Apple notarization, clean `macos-15` verification, and Homebrew tap PR automation), `launchd` template, ADRs, Code of Conduct, and GitHub issue/PR templates.

### Hardware status
- Hardware-verified target: AMD Radeon AI PRO R9700 (`1002:7551`, `gfx1201`) over Thunderbolt 5 (verified on both the signed/notarized release archive and a cold source build).
- RDNA 3 and other RDNA 4 GPUs are experimental / community-tested.

[Unreleased]: https://github.com/trozzelle/macrdna/compare/v0.1.0...HEAD
[0.1.0]: https://github.com/trozzelle/macrdna/releases/tag/v0.1.0
