# Gaming Recipe (DXVK + vkd3d-proton over Mesa RADV)

Opt-in recipe that stages pinned **DXVK** v2.6.1 (Direct3D 8/9/10/11 → Vulkan) and **vkd3d-proton** v2.14.1 (Direct3D 12 → Vulkan) release DLLs under `<prefix>/apps/gaming/` and launches Windows games via CrossOver / Wine (both Rosetta 2 `x86_64` bottles and native `arm64` WoW64 builds) against `macrdna`'s universal `arm64 + x86_64` Mesa RADV ICD.

## Prerequisites

1. Build the universal RADV runtime and stage it into the SDK prefix. A Rosetta 2 (`x86_64`) Wine process loads the `x86_64` slices of `libvulkan_radeon`, `libmacrdna_wsi_metal`, `libdrm_mlg`, `libmlg_drm`, and `libmacrdna_metal`, so all five libraries must be universal. From a `macrdna` source checkout:
   ```sh
   make radv-universal && ./install.sh --stage-existing   # restage; the x86_64 slices are kept
   bash scripts/install-prefix.sh --radv-universal        # or build and stage everything in one step
   ```
   `bash scripts/install-prefix.sh --only-extra radv --radv-universal` refreshes only the RADV libraries of an existing prefix. `macrdna runtime install radv` builds the `arm64`-only driver, which serves native `arm64` WoW64 Wine but not Rosetta 2 bottles; `macrdna app install gaming` warns when a library lacks its `x86_64` slice.
2. Start `macrdnad` with the gaming DART preset:
   ```sh
   macrdna daemon --gaming            # present on the Mac screen through the Metal WSI
   macrdna daemon --gaming --display  # scan out directly on a monitor wired to the AMD GPU
   ```
3. Install CrossOver or Wine (`brew install --cask wine-stable` or CrossOver.app), `zstd` (`brew install zstd`), which unpacks the vkd3d-proton archive, and `cmake` (`brew install cmake`) with the Xcode command line tools, which build the Vulkan loader (skip that step with `--no-vulkan-loader`).

## Install & Run

```sh
macrdna app install gaming
macrdna app run gaming -- --bottle ~/Games/prefix -- game.exe
macrdna app run gaming -- --output auto --mode fullscreen --bottle ~/Games/prefix -- game.exe
CX_BOTTLE=Steam macrdna app run gaming -- game.exe   # an existing CrossOver bottle, by name
```

`run` is the default mode of this recipe and `bottle` configures CrossOver bottles (below); `macrdna app serve gaming` is rejected. `--output` and `--mode` are passed to `macrdna exec vulkan` when it supports them and are otherwise exported as `MLG_WSI_OUTPUT` and `MLG_WSI_MODE`. `--dry-run` prints the resulting command without starting anything.

## CrossOver and Steam without a terminal

`macrdna app run gaming` sets the AMD GPU up for one launch. CrossOver.app and Steam started from the GUI never see that environment: CrossOver's `wine` drops `WINEDLLOVERRIDES`, and the bottle's own `cxbottle.conf`, `user.reg` and DLLs are all it reads. `bottle` writes those once, so every later launch from CrossOver.app or Steam runs on the AMD GPU.

```sh
macrdna app run gaming -- bottle list                  # the bottles CrossOver knows about
macrdna app run gaming -- bottle enable Steam          # Mac-screen Metal WSI presentation
macrdna app run gaming -- bottle enable Steam --output auto --mode fullscreen --hud fps
macrdna app run gaming -- bottle status Steam
macrdna app run gaming -- bottle disable Steam         # everything back as it was
```

`recipes/gaming/bottle.sh` takes the same commands directly (`bottle.sh --prefix <dir> enable Steam`). A bottle is a name looked up in `CX_BOTTLE_PATH` or a path that contains a slash, such as `./Steam`. Without `CX_BOTTLE_PATH` the lookup uses the `BottlePath` that CrossOver itself is set to (the `com.codeweavers.CrossOver` preference, then `[CrossOver]` `BottlePath` in `~/Library/Application Support/CrossOver/CrossOver.conf`) when it names an existing directory, else `~/Library/Application Support/CrossOver/Bottles`. `--bottle` and `--wine` do not apply to `bottle` mode: `run.sh --bottle X bottle ...` is rejected, and the bottle goes after `bottle` (`bottle enable X`). Quit CrossOver and every program in the bottle first: `enable` and `disable` refuse to change a bottle that a running `wineserver` holds (found with `lsof`) unless `--force` is given. `--dry-run` prints the plan and changes nothing.

`enable` needs the RADV ICD, the staged DXVK and vkd3d-proton DLLs (`macrdna app install gaming`) and an `x86_64` Khronos `libvulkan.1.dylib`: the one the installer builds, else `$VULKAN_SDK/lib`, `/usr/local/lib` or `/opt/homebrew/lib`, or the file named by `CX_LIBVULKAN`. In the bottle it:

- copies the 64-bit DXVK and vkd3d-proton DLLs into `drive_c/windows/system32` and the 32-bit ones into `syswow64`;
- sets `"d3d8"`, `"d3d9"`, `"d3d10core"`, `"d3d11"`, `"d3d12"`, `"d3d12core"` and `"dxgi"` to `native,builtin` in the `[Software\\Wine\\DllOverrides]` section of `user.reg`, so CrossOver loads the staged DLLs;
- sets `CX_GRAPHICS_BACKEND=wined3d` (CrossOver honors `CX_LIBVULKAN` only under that backend), `CX_LIBVULKAN`, `VK_ICD_FILENAMES`, `VK_DRIVER_FILES` and `MACRDNA_SOCKET` (`--socket`, else `$MACRDNA_SOCKET`, else `/tmp/macrdnad.sock`) in the `[EnvironmentVariables]` section of `cxbottle.conf`, plus `MLG_WSI_OUTPUT`, `MLG_WSI_MODE` and `DXVK_HUD` when `--output`, `--mode` and `--hud` are given.

Every other line of both files is left alone. The edits follow CrossOver's own config syntax: `[EnvironmentVariables]` is matched in any letter case, with an optional trailing `; comment`; keys are matched in any letter case, quoted or not; an inline `; comment` after a value is not part of the value; and CRLF line endings, or a missing final newline, are kept. `enable` refuses values that CrossOver would expand or misread when it loads the bottle (a `"`, backslash, line break, `${...}` or a leading or `:`-preceded `~`) instead of writing them. It also refuses a bottle whose `cxbottle.conf`, `user.reg`, state or backup is a symbolic link, or whose `drive_c`, `drive_c/windows`, `system32` or `syswow64` resolves outside the bottle; a link that stays inside the bottle is fine. A `user.reg` that is missing or empty is created with the Wine registry header, and `disable` removes it again unless Wine has added other sections to it since.

The first `enable` saves the values, DLLs and sections it replaces in `<bottle>/.macrdna-gaming.state` and `<bottle>/.macrdna-gaming.backup`, completing both before it changes anything in the bottle, so an interrupted first `enable` leaves the bottle as it was. A DLL that is a symbolic link, live or dangling, is backed up and restored as that link without following it, and `enable` replaces it with a real file rather than writing through it. `disable` restores everything exactly, so a bottle that used `CX_GRAPHICS_BACKEND=d3dmetal` returns to it. Running `enable` again is safe: it updates the settings, drops `--output`, `--mode` and `--hud` settings you leave out (so omitting `--output` returns to Mac-screen presentation) and never overwrites the saved originals. `status` shows the values a bottle currently carries, whether the seven overrides are set and whether the DLLs are staged.

Start `macrdnad` with `macrdna daemon --gaming` (add `--display` for direct scanout) before launching. Games started from the bottle then run on the AMD GPU from the CrossOver.app and Steam interfaces. For direct scanout on one game only, leave `--output` out of `enable` and set the game's Steam Launch Options instead:

```
MLG_WSI_OUTPUT=auto MLG_WSI_MODE=fullscreen %command%
```

## What the installer does

- Downloads the DXVK, vkd3d-proton, Vulkan-Headers and Vulkan-Loader archives and checks them against pinned SHA-256 digests before extracting; a cached archive is checked the same way. Use `MACRDNA_DXVK_URL` / `MACRDNA_DXVK_SHA256`, `MACRDNA_VKD3D_URL` / `MACRDNA_VKD3D_SHA256`, `MACRDNA_VULKAN_HEADERS_URL` / `MACRDNA_VULKAN_HEADERS_SHA256` and `MACRDNA_VULKAN_LOADER_URL` / `MACRDNA_VULKAN_LOADER_SHA256` together to install from a mirror.
- Builds the pinned Khronos Vulkan-Loader v1.4.363.0 for `arm64` and `x86_64` and combines the slices into a universal `<prefix>/apps/gaming/lib/libvulkan.1.dylib` (install name `@rpath/libvulkan.1.dylib`, ad-hoc signed, with a `libvulkan.dylib` link). The deployment target is `MACOS_MIN_VERSION` (default `MACOSX_DEPLOYMENT_TARGET`, else 15.0). `--no-vulkan-loader` skips this step and the `cmake` requirement.
- Builds and unpacks everything in a scratch directory first and only then moves it into `<prefix>/apps/gaming/`, so a failed Vulkan loader build or a bad archive leaves a fresh prefix untouched and an existing installation intact. `--no-vulkan-loader` also removes a `libvulkan.1.dylib` and `libvulkan.dylib` staged by an earlier run, so a bundled loader does not keep overriding the system or SDK loader.
- Builds `bench_micro` (`<prefix>/apps/gaming/bin/bench_micro`) and stages the unattended gaming benchmark harness into `<prefix>/apps/gaming/bench/`.
- Writes the `macrdna-wine` launcher to `<prefix>/apps/gaming/bin/`.

## What the launcher does

`macrdna-wine` runs the Wine given by `--wine` / `MACRDNA_WINE_BIN`, else CrossOver.app, else `wine64` or `wine` from `PATH`. For the Wine prefix in `WINEPREFIX` (set by `--bottle`; a relative path is made absolute):

- a prefix that does not exist yet is created with `wineboot -u`;
- the 64-bit DXVK and vkd3d-proton DLLs are copied into `drive_c/windows/system32`, and the 32-bit ones into `drive_c/windows/syswow64` for 32-bit games;
- `WINEDLLOVERRIDES` selects the native DLLs.

Without `--bottle` the default `~/.wine` prefix is used only once Wine has created it.

Standard Wine (not CrossOver) gets `<prefix>/apps/gaming/lib` at the front of `DYLD_FALLBACK_LIBRARY_PATH` when the staged loader exists, so it resolves the universal Khronos loader ahead of an `arm64`-only `/opt/homebrew/lib/libvulkan.1.dylib`. Under System Integrity Protection (SIP), macOS drops `DYLD_*` variables when it starts a `#!/bin/sh` or `#!/usr/bin/env` script, so point `--wine` / `MACRDNA_WINE_BIN` directly at the Mach-O `wine` or `wine64` binary, not at a wrapper script, to keep `DYLD_FALLBACK_LIBRARY_PATH`.

### CrossOver

CrossOver's `wine` ignores `WINEPREFIX` and discards `WINEDLLOVERRIDES`, so when `cxbottle` sits next to the `wine` in use the launcher drives CrossOver through its own options instead:

- `--bottle <path>` names the bottle by absolute path. A path that does not exist yet, or is an empty directory, is created with `cxbottle --create --template win10_64`; a directory that holds other files is refused.
- `CX_BOTTLE=<name>` selects an existing bottle by name, looked up in `CX_BOTTLE_PATH` (default `~/Library/Application Support/CrossOver/Bottles`); an absolute path works too. `--bottle` wins when both are given.
- With neither, CrossOver's `default` bottle is used, and the DLLs are staged only once it exists.

The game then starts as `wine --bottle <bottle> --dll <overrides> --env <environment> -- <args>`: `--bottle` is left out for the default bottle, and the caller's `WINEDLLOVERRIDES` stays in `--dll`.

CrossOver loads the Vulkan loader into its `wineloader`, so the launcher looks for a `libvulkan.1.dylib` with that architecture (`x86_64`, unless the `wineloader` next to `wine` has only an `arm64` slice) and passes `CX_GRAPHICS_BACKEND=wined3d` and `CX_LIBVULKAN=<loader>` in `--env`. The backend is `wined3d` because CrossOver's `win32u.so` honors `CX_LIBVULKAN` only under the `wined3d` graphics backend; `dxvk`, `d3dmetal` and `dxmt` make it force MoltenVK (`libMoltenVK.dylib`) or D3DMetal instead. Direct3D 8-12 still runs on the staged native DXVK and vkd3d-proton DLLs, which `--dll ...=n,b` keeps ahead of CrossOver's built-in Direct3D, so `wined3d` only supplies the Vulkan loader path. CrossOver applies `--env` after it reads the bottle's `cxbottle.conf`, so this overrides a per-bottle `CX_GRAPHICS_BACKEND` (such as `d3dmetal`) without changing the bottle. The loader is the first one with the right slice among `<prefix>/apps/gaming/lib`, `<prefix>/lib`, `$VULKAN_SDK/lib`, `/usr/local/lib` and `/opt/homebrew/lib`; when none qualifies the launcher warns that CrossOver falls back to MoltenVK. A `CX_GRAPHICS_BACKEND` or `CX_LIBVULKAN` in the caller's environment is used as given (a `CX_GRAPHICS_BACKEND` other than `wined3d`, such as `dxvk` or `d3dmetal`, makes CrossOver ignore `CX_LIBVULKAN`), and a `CX_ENV` is appended last, so it still overrides both.

## Unattended Gaming Benchmark (`macrdna gaming bench`)

`macrdna gaming bench` profiles Satisfactory in an isolated private CrossOver bottle against Mesa RADV, pairing `/macrdna_wsi_stats_<pid>` frame timestamps, `macrdna-stat --json` telemetry, and `SIGUSR1` `macrdnad` diagnostics under a `macrdna gpu run --device amd` lease.

```sh
# 1. Clone a private fixture bottle (never modifies the source bottle)
macrdna gaming bench prepare --source-bottle Steam-ARM --save MyFactory

# 2. Run DX12, DX11, and Vulkan across the default 3-view route (start, right, left)
macrdna gaming bench run --apis dx12,dx11,vulkan --repeats 3 --out ~/bench-baseline

# 3. Compare baseline vs candidate reports
macrdna gaming bench compare ~/bench-baseline ~/bench-candidate
```

Key options and invariants:

- **CrossOver selection:** Pass `--crossover-app <path>` or set `MACRDNA_CROSSOVER_APP`. By default, ARM64 WoW64 bottles (`WineArch = "arm64"`, such as `Steam-ARM`) auto-select `/Applications/CrossOver Preview.app`, while Rosetta 2 bottles select `/Applications/CrossOver.app`. The runner verifies that `libvulkan.1.dylib` and RADV client libraries include the `wineloader` architecture slice (`arm64` or `x86_64`).
- **Private fixture and bottle-local gamepad:** `prepare` clones the game into `~/Library/Application Support/macrdna/bench/fixtures/<scene>/` (requires `x86_64-w64-mingw32-gcc` from `mingw-w64` at run time). `bench_pad.c` compiles into a bottle-local `xinput1_4.dll` for deterministic multi-view routes (`start`, `right`, `left`) with `scene.png`/`end.png` luminance `view_drift` checks and no global HID injection.
- **Controlled overrides:** `--env KEY=VALUE` accepts `RADV_`, `VKD3D_`, `DXVK_`, `MESA_`, `AMD_`, and non-runner `MACRDNA_` toggles (quoted via CrossOver `cx_env_quote`), while rejecting runner-owned log/socket vars (`DXVK_LOG_LEVEL`, `DXVK_LOG_PATH`, `VKD3D_DEBUG`, `VKD3D_LOG_FILE`) and `--variant`-owned `VKD3D_DISABLE_EXTENSIONS`. `--game-arg` rejects RHI, window, and resolution flags.
- **Report & exit codes:** `report.json` records `daemon_build_id`, `gpu_name`, `runtime_sha256` across driver/WSI/DRM/DXVK/vkd3d-proton/loader binaries, `overrides`, and per-view metrics. Exit `0` indicates a clean run; exit `3` (`measurements_ok: true`, non-empty `exit_failures`) indicates valid measurements followed by a post-shutdown exit fault. `compare` flags any `runtime_sha256`, `daemon_build_id`, or `--env` mismatches and prints a per-view delta table.

## Synthetic RADV Microbenchmark (`bench_micro`)

`<prefix>/apps/gaming/bin/bench_micro` is a standalone headless Vulkan 1.2 C11 microbenchmark (loading `libvulkan.1.dylib` dynamically) runnable through `macrdna exec vulkan`:

```sh
macrdna gpu run --device amd -- macrdna exec vulkan -- ~/.local/macrdna/apps/gaming/bin/bench_micro --json
```

Subtests (`--test cs_rate|ib_copy|desc_load|all`, `--iters N`, `--batch N`, `--json`):

- `cs_rate`: tiny compute dispatches with timeline semaphore waits (`--batch 1` and `--batch 16`) measuring submits/s and submit/wait p50/p99 latency.
- `ib_copy`: 4 KiB, 64 KiB, and 512 KiB recorded command buffers measuring GPU/wall p50/p99 latency and effective IB throughput.
- `desc_load`: 64k scalar UBO/descriptor loads (`HOST_VISIBLE` vs `DEVICE_LOCAL`, plus `VK_EXT_descriptor_buffer` when supported).
