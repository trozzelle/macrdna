# Changelog

All notable changes to macrdna are documented here. The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and the project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Added
- **`macrdna gpu queue` and `macrdna gpu clean [--keep N]`:** `queue` lists running jobs and the FIFO wait queue with each job's position, pause blocking, and device reservations (`--json` for scripts); `clean` reaps dead workers and drops finished job history and logs, keeping the `N` newest (0..50, default 0).
- **`--no-persist` alias for `--no-save`** on `macrdna power set` and `macrdna power reset`.

### Fixed
- **Release installer (`scripts/install-release.sh`):** refuses to replace system directories, the home directory and its standard subdirectories, source checkouts, unreadable directories, and non-empty directories that are not a macrdna installation, comparing the prefix in its physical form and by file identity, and its spelling case-insensitively, so relative paths, `.` and `..` segments, symlinked parent directories (including a symlink to `/`), symlinks to a protected directory, and case or Unicode normalization variants cannot bypass the check; keeps installed recipe apps (`apps/`) across in-place upgrades and restores the previous installation intact if carrying them over fails or the upgrade is interrupted (`SIGHUP`, `SIGINT`, `SIGTERM`); bounds the latest-release lookup with connect and total timeouts; and rejects archives that are not a macrdna release tree.
- **LaunchAgent plists (`macrdna service install`):** every value embedded in the `macrdnad`, `llama-server`, `loom-serve`, and `dock-agent` agents (options, inherited environment, PATH, install, binary, and log paths) must be valid UTF-8 without ASCII control characters (other than TAB, LF, and CR) or the noncharacters U+FFFE and U+FFFF that XML 1.0 forbids; the first offending value is named and nothing is written. All agents are rendered before any running service is stopped.
- **GPU scheduler text:** job commands, labels, working directories, the `gpu submit` state directory (which holds recorded job logs), and `gpu pause --reason` must be valid UTF-8, and a scheduler state that is not valid UTF-8 is never saved (`-EILSEQ`).

## [0.3.2] - 2026-12-09

### Fixed
- **Self-contained `macrdna runtime install firmware-all`:** implemented pinned `linux-firmware` sparse-checkout, exact commit + 36-entry SHA-256 verification, and atomic staging natively inside `macrdna runtime` so Homebrew, `.pkg`, and tarball installs work with no source checkout. Installed firmware lives in `$XDG_DATA_HOME/macrdna/firmware/amdgpu/` (default `~/.local/share/macrdna/firmware/amdgpu/`), survives package upgrades, is resolved ahead of the bundled prefix firmware by `macrdnad` and `macrdna doctor`, and is cleaned up by `macrdna runtime remove firmware-all` and `macrdna uninstall --purge`.
- **Offline daemon diagnostics (`macrdna status`, `macrdna service status`, `macrdna-stat`):** when `macrdnad` is unreachable, interactive status output now reports LaunchAgent state, PCIe AMD GPU presence, the sanitized last informative line from `~/Library/Logs/macrdna/macrdnad.log`, and concrete next steps instead of raw `No such file or directory`, while preserving `--json`, `--gfx-target`, `--watch`, and exit code `1` for scripts.

## [0.3.1] - 2026-12-09

### Fixed
- **Homebrew Mach-O relocation (`-Wl,-headerpad_max_install_names`):** linked every Makefile-built Mach-O dylib and executable (`libhsa-runtime64.0.1.0.dylib`, `libmlg_drm.dylib`, `libdrm_mlg.dylib`, `libmacrdna_metal.dylib`, `macrdnad`, `macrdna`, `macrdna-probe`, `macrdna-stat`) with `-Wl,-headerpad_max_install_names` so Homebrew's `fix_dynamic_linkage` and `install_name_tool` relocations succeed without `MachO::HeaderPadError`, with a regression test in `tests/test_sdk_consumer.sh`.

### Changed
- **Repository layout cleanup:** inlined `lychee` flags in `Makefile` (removing `.lychee.toml`) and moved `THIRD_PARTY_LICENSES.md` into `LICENSES/THIRD_PARTY_LICENSES.md` (preserving the staged `share/macrdna/licenses/THIRD_PARTY_LICENSES.md` output path).

## [0.3.0] - 2026-12-08

### Added
- **Formatting, linting, and static-hygiene tooling:** added `.editorconfig`, `.clang-format`, `.gitattributes`, `.lychee.toml`, opt-in `.pre-commit-config.yaml`, and `Makefile` `lint` (`shellcheck`, `ruff`, `actionlint`, `lychee`), `format`, and `format-check` targets.
- **Offline code coverage (`make coverage`):** added `llvm-profdata` + `llvm-cov` coverage reporting for the offline C/C++ unit test suites under `build/cov/`.
- **libFuzzer harnesses (`make fuzz`):** added ASan/UBSan libFuzzer harnesses under `tests/fuzz/` for Wire v2 framing/extents (`fuzz_wire.c`), ARM64 BAR2 trap emulation (`fuzz_bar_trap.c`, macOS), `power.json` (`fuzz_power_config.c`), and CLI JSON (`fuzz_cli_json.cpp`), plus a 10s/target fuzz smoke run in CI.
- **CI & supply-chain hardening:** added a fast `ubuntu-24.04` lint, format, Conventional Commits PR title, Markdown link, and libFuzzer smoke job to `.github/workflows/ci.yml`; pinned all GitHub Actions in `ci.yml` and `release.yml` to commit SHAs (`checkout@v7.0.1`, `cache@v6.1.0`, `upload-artifact@v7.0.2`, `download-artifact@v8.0.2`); and enabled weekly Dependabot updates for `github-actions` (`.github/dependabot.yml`).

### Changed
- **Build hardening:** enabled `-MMD -MP` automatic header dependency tracking across all object rules and stricter compiler warnings (`-Wshadow -Wformat=2 -Wundef`, plus `-Wstrict-prototypes` for C) on macrdna's own `src/` and `tests/` targets while keeping `third_party/mac_linuxgpu` flags unchanged.

### Fixed
- **Shell script hygiene:** removed unused `NO_DEPS` variable in `scripts/install-prefix.sh` (preserving `--no-deps` compatibility) and replaced `A && B || C` chains with explicit `if`/`else` blocks across `recipes/*/run.sh`, `scripts/build-pkg.sh`, `scripts/sign-release.sh`, and `tests/test_recipes_offline.sh` for clean `shellcheck` 0.9+ compliance.

## [0.2.2] - 2026-12-08

### Added
- **Automatic Vulkan & third-party engine SDK discovery:**
  - Zero-dependency C11/C++ `<macrdna/discover.h>` header (`include/macrdna/discover.h`) and pure-stdlib Python `macrdna_discover.py` (`share/macrdna/python/macrdna_discover.py`) implementing 4-tier discovery (env overrides → `~/.config/macrdna/sdk.json` → `/Library/Application Support/macrdna/sdk.json` → well-known prefixes) plus non-blocking daemon liveness probes.
  - Symlink-safe `macrdnaConfig.cmake` (`REALPATH` resolution) and self-contained `$ROCM_PATH/lib` relative symlinks (`libamdhip64*.dylib`, `libhsa-runtime64*.dylib`) without touching `/opt/rocm`.
  - CLI discovery commands (`macrdna sdk info [--json]`, `macrdna sdk register [--no-vulkan] [--force]`, `macrdna sdk unregister [--all]`, and `MACRDNA_HSA_LIB` in `macrdna sdk env`), integrated into `macrdna setup [--no-register]`, `macrdna runtime install|remove`, `macrdna doctor` (`vulkan_discovery`), and `macrdna uninstall`.
  - Automatic Vulkan ICD (`macrdna_radeon_icd.json`), `pkg-config`, CMake, and `sdk.json` registrations across `.pkg`, Homebrew, `install.sh`, and `scripts/install-release.sh` (with `--no-register` opt-out and duplicate-ICD prevention), plus an **Integrating Third-Party Engines** guide in `docs/SDK.md`.

### Changed
- **Documentation & licensing notices:** updated `README.md` install examples, clarified Developer ID signing and Apple notarization status, documented `GGML_VK_DISABLE_HOST_VISIBLE_VIDMEM` and Homebrew setup/uninstall steps, updated `THIRD_PARTY_LICENSES.md` to cover `.pkg` installers and include a GPL-2.0 §3(b) corresponding-source offer, and synced Markdown documentation with the current CLI and SDK.

### Fixed
- **Wire v2 shutdown & GPU scheduler races:** used a self-pipe wakeup + `poll()` to avoid Darwin `AF_UNIX` `shutdown`/`recvmsg` hangs, re-checked `cancel_requested` after reaping child processes in `macrdna gpu`, parsed per-slice `otool -L` headers for universal Mach-O dylibs in `scripts/install-prefix.sh`, and replaced fixed sleeps in delayed wire reply tests with a condvar gate and monotonic sequence counters.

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

[Unreleased]: https://github.com/trozzelle/macrdna/compare/v0.3.2...HEAD
[0.3.2]: https://github.com/trozzelle/macrdna/compare/v0.3.1...v0.3.2
[0.3.1]: https://github.com/trozzelle/macrdna/compare/v0.3.0...v0.3.1
[0.3.0]: https://github.com/trozzelle/macrdna/compare/v0.2.2...v0.3.0
[0.2.2]: https://github.com/trozzelle/macrdna/compare/v0.2.0...v0.2.2
[0.2.0]: https://github.com/trozzelle/macrdna/compare/v0.1.0...v0.2.0
[0.1.0]: https://github.com/trozzelle/macrdna/releases/tag/v0.1.0
