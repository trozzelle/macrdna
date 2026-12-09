# Third-Party Licenses & Binary Distribution Notices

`macrdna`'s original source code in this repository is licensed under the **MIT License** (see [LICENSE](../LICENSE)).

Prebuilt `macrdna` binary distributions (`macrdna-<version>-macos-arm64.tar.gz` and `macrdna-<version>-macos-arm64.pkg`) and builds linking optional or third-party components include software and firmware governed by the licenses below. Every prebuilt release archive and installer stages full copies of these license texts under `share/macrdna/licenses/` and alongside external firmware under `share/macrdna/firmware/amdgpu/`.

---

## 1. `macrdnad` — `mac_linuxgpu` & Upstream Linux Kernel (`amdgpu` / `amdkfd` / DRM / TTM)

- **Components:** `libexec/macrdna/macrdnad`, `libexec/macrdna/macrdna-probe`, `lib/libmlg_drm.dylib`, `lib/libdrm_mlg.dylib`
- **Upstream Projects:**
  - [`lemonade-sdk/mac_linuxgpu`](https://github.com/lemonade-sdk/mac_linuxgpu) (fetched unmodified at pinned commit via `scripts/fetch-mac-linuxgpu.sh`): **MIT OR GPL-2.0-only**, Copyright (c) 2026 Geramy Loveless (`LICENSES/mac_linuxgpu-LICENSE.txt`).
  - Upstream Linux kernel `amdgpu`, `amdkfd`, DRM, TTM, and kernel library helpers compiled into `libmacamgdu-macrdna.a` via `mk/macrdna_lib.mk`: **GPL-2.0-only** and **GPL-2.0 OR MIT** (`LICENSES/GPL-2.0-only.txt`).
- **Binary Distribution Notice (GPL-2.0-only):** Because `macrdnad` statically links `GPL-2.0-only` Linux kernel source files, distributed `macrdnad` binaries as a combined work are governed by **GNU General Public License version 2.0 only** (`LICENSES/GPL-2.0-only.txt`).
- **Corresponding Source:** Complete corresponding source for `macrdnad` is available from this repository (tagged at the matching `v<version>` release), `lemonade-sdk/mac_linuxgpu` at the commit pinned in `scripts/fetch-mac-linuxgpu.sh`, and the Linux kernel commit pinned by `mac_linuxgpu`'s `third_party/linux` submodule. In accordance with GPL-2.0 §3(b), the maintainers will also provide a machine-readable copy of the complete corresponding source for any distributed `macrdnad` binary upon request via a GitHub issue on this repository for at least three years from the release date.
- **Isolation from Other Binaries:** `bin/macrdna`, `bin/macrdna-stat`, and `lib/libmacrdna_metal.dylib` do **not** link `libmacamgdu-macrdna.a` or GPL kernel code; they communicate with `macrdnad` strictly over a local Unix domain socket (Wire v2) or via dynamic loading of runtime libraries.

---

## 2. AMD GPU Microcode Firmware (`linux-firmware`)

- **Components:** Separate runtime data files under `share/macrdna/firmware/amdgpu/*.bin`, `share/macrdna/firmware/amdgpu/LICENSE.amdgpu`, and `share/macrdna/firmware/amdgpu/WHENCE`.
- **License:** Redistributable binary microcode license (`LICENSES/LICENSE.amdgpu.txt`), Copyright (C) 2024 Advanced Micro Devices, Inc. All rights reserved.
- **Separation Boundary:** AMD firmware blobs are **not** statically embedded into `macrdnad` (`EMBED_FIRMWARE := 0` in `mk/macrdna_lib.mk`). `macrdnad` loads `amdgpu/*.bin` at runtime from external files on disk (`$MACRDNA_FW_DIR` or `share/macrdna/firmware/amdgpu/`).
- **Redistribution Terms:** Redistributions of `amdgpu/*.bin` must reproduce `LICENSE.amdgpu` and `WHENCE`.

---

## 3. `ROCm/hrx-system` (`libamdf`, `libhrx` / `libamdhip64.dylib`, `hrx-info`, `loom-serve`)

- **Components:** `lib/libamdhip64.dylib` (and `lib/libamdhip64.7.dylib`), `libexec/macrdna/hrx-info`, and optional recipe binaries `apps/loom/bin/loom-serve`, `apps/loom/bin/amdf-info`.
- **Upstream Project:** [`ROCm/hrx-system`](https://github.com/ROCm/hrx-system) (fetched at pinned commit in `scripts/build-hip.sh` and `recipes/loom/install.sh`).
- **License:** **Apache License 2.0 WITH LLVM-exception** (`LICENSES/Apache-2.0-WITH-LLVM-exception.txt`).
- **Notice of Modifications (Apache-2.0 §4(b)):** `macrdna` applies `patches/hrx-system/macrdna-macos-arm64.patch` to enable native macOS `arm64` compilation and route `libamdf` DRM/KFD operations through `libmlg_drm.dylib`. The full patchset is included under `patches/hrx-system/`.

---

## 4. ROCm Sysroot (`hip-dev` Headers & `rocm-device-libs` Bitcode)

- **Components:** `share/macrdna/rocm-sysroot/` (fetched via `scripts/fetch-rocm-sysroot.sh` from AMD ROCm 7.0 packages `hip-dev` and `rocm-device-libs`).
- **Licenses:**
  - `rocm-device-libs`: **University of Illinois/NCSA Open Source License** (`LICENSES/NCSA-ROCm-Device-Libs.txt`), Copyright (c) 2014-2016 Advanced Micro Devices, Inc.
  - `hip-dev` headers: **MIT License**, Copyright (c) Advanced Micro Devices, Inc.

---

## 5. Mesa RADV Vulkan Driver (`libvulkan_radeon.dylib`)

- **Components:** `lib/libvulkan_radeon.dylib` and `share/vulkan/icd.d/radeon_icd.json` (built from Mesa 26.2.4 via `scripts/build-radv.sh`, bundled by default in prebuilt release archives).
- **Upstream Project:** [Mesa 3D](https://mesa3d.org) (fetched at pinned tag `mesa-26.2.4` via `mac_linuxgpu`'s upstream manifest).
- **Licenses:** Core Mesa and RADV are licensed primarily under the **MIT License** (`LICENSES/Mesa-MIT.txt`), with component license notices and Khronos conformance disclaimer documented in `LICENSES/Mesa-LICENSE.rst`.

---

## 6. Native HSA Runtime (`libhsa-runtime64.dylib`)

- **Components:** `lib/libhsa-runtime64.0.1.0.dylib` (and `libhsa-runtime64.1.dylib` / `libhsa-runtime64.dylib` symlinks; bundled by default in prebuilt release archives).
- **Upstream Project:** ROCR / HSA runtime sources carried by [`lemonade-sdk/mac_linuxgpu`](https://github.com/lemonade-sdk/mac_linuxgpu) (`hsa/`).
- **License:** **University of Illinois/NCSA Open Source License** (`LICENSES/NCSA-ROCR-Runtime.txt`), Copyright (c) 2014-2024 Advanced Micro Devices, Inc.

---

## 7. External & Opt-In Dependencies (Not Bundled in Release Archives)

- **`TinyGPU.app` (`org.tinygrad.tinygpu.driver2`):** Unmodified, Apple-signed, notarized PCIDriverKit extension by [tinygrad](https://github.com/tinygrad/tinygpu_releases) (**MIT License**). Installed separately by the user; never modified or redistributed in `macrdna` archives.
- **Opt-In App Recipes (`recipes/`):** `llama.cpp` (**MIT License**), `stable-diffusion.cpp` (**MIT License**), and `ROCm/hrx-system` `loom-serve` (**Apache-2.0 WITH LLVM-exception**), fetched and built strictly on user opt-in.
