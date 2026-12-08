# Changelog

All notable changes to macrdna are documented here. The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and the project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Changed
- **Documentation & licensing notices:** updated `README.md` install examples to `v0.2.0`, clarified Developer ID signing and Apple notarization status, updated `THIRD_PARTY_LICENSES.md` to cover `.pkg` installers and include a GPL-2.0 §3(b) corresponding-source offer, and synced Markdown documentation with the current CLI and SDK.

### Fixed
- **Offline wire test synchronization:** replaced fixed sleeps in delayed wire reply tests with a condvar gate and monotonic sequence counters.

## [0.2.0] - 2026-12-07

### Added
- **Guided first-run setup (`macrdna setup`):** idempotent onboarding wizard (`--yes`, `--no-service`, `--no-wait`, `--wait-secs`, `--socket`) that checks the Apple Silicon host and prefix, installs stock Apple-signed `TinyGPU.app` (`TeamIdentifier=9YG3G8543N`), opens System Settings to Driver Extensions and polls until `org.tinygrad.tinygpu.driver2` is active, checks Thunderbolt AMD GPU visibility, and optionally installs and verifies the `com.macrdna.macrdnad` LaunchAgent.
- **Clean uninstall (`macrdna uninstall`):** install-method-aware uninstaller (`--yes`, `--purge`, `--dry-run`) handling macOS `.pkg` (`/opt/macrdna`, `/etc/paths.d/macrdna`, `com.macrdna.pkg.core` receipt), `install.sh` prefixes (including relative `~/.local/bin` symlinks), and Homebrew guidance, while refusing `sudo` invocations, protecting system/user directories, and leaving `TinyGPU.app` untouched.
- **Signed, notarized macOS `.pkg` installer:** automated `scripts/build-pkg.sh` and Apple Installer templates targeting Apple Silicon macOS `15.0+` (`/opt/macrdna` + `/etc/paths.d/macrdna`), wired into `.github/workflows/release.yml` with Developer ID Installer signing, Apple notarization, stapling, and `macos-15` payload/signature verification.

### Changed
- **Release assets:** omit `macrdna.rb` from GitHub Release assets and `SHA256SUMS` (formula delivery continues via `trozzelle/homebrew-tap` PR automation).
- **Onboarding & docs:** point Homebrew caveats, `install.sh` post-install steps, `README.md`, and `docs/CLI.md` directly at `macrdna setup` and `macrdna uninstall`.

### Fixed
- **Offline test & `codesign` hardening:** pass `--` before `TinyGPU.app` paths in `macrdna doctor` `codesign` checks and make `make test-asan` fail fast on any non-zero test binary exit.

## [0.1.0] - 2026-12-07

Initial release.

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

[Unreleased]: https://github.com/trozzelle/macrdna/compare/v0.2.0...HEAD
[0.2.0]: https://github.com/trozzelle/macrdna/compare/v0.1.0...v0.2.0
[0.1.0]: https://github.com/trozzelle/macrdna/releases/tag/v0.1.0
