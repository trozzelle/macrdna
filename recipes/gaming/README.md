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
3. Install CrossOver or Wine (`brew install --cask wine-stable` or CrossOver.app) and `zstd` (`brew install zstd`), which unpacks the vkd3d-proton archive.

## Install & Run

```sh
macrdna app install gaming
macrdna app run gaming -- --bottle ~/Games/prefix -- game.exe
macrdna app run gaming -- --output auto --mode fullscreen --bottle ~/Games/prefix -- game.exe
CX_BOTTLE=Steam macrdna app run gaming -- game.exe   # an existing CrossOver bottle, by name
```

`run` is the only mode of this recipe (`macrdna app serve gaming` is rejected). `--output` and `--mode` are passed to `macrdna exec vulkan` when it supports them and are otherwise exported as `MLG_WSI_OUTPUT` and `MLG_WSI_MODE`. `--dry-run` prints the resulting command without starting anything.

## What the installer does

- Downloads both archives and checks them against pinned SHA-256 digests before extracting; a cached archive is checked the same way. Use `MACRDNA_DXVK_URL` / `MACRDNA_DXVK_SHA256` and `MACRDNA_VKD3D_URL` / `MACRDNA_VKD3D_SHA256` together to install from a mirror.
- Writes the `macrdna-wine` launcher to `<prefix>/apps/gaming/bin/`.

## What the launcher does

`macrdna-wine` runs the Wine given by `--wine` / `MACRDNA_WINE_BIN`, else CrossOver.app, else `wine64` or `wine` from `PATH`. For the Wine prefix in `WINEPREFIX` (set by `--bottle`; a relative path is made absolute):

- a prefix that does not exist yet is created with `wineboot -u`;
- the 64-bit DXVK and vkd3d-proton DLLs are copied into `drive_c/windows/system32`, and the 32-bit ones into `drive_c/windows/syswow64` for 32-bit games;
- `WINEDLLOVERRIDES` selects the native DLLs.

Without `--bottle` the default `~/.wine` prefix is used only once Wine has created it.

### CrossOver

CrossOver's `wine` ignores `WINEPREFIX` and discards `WINEDLLOVERRIDES`, so when `cxbottle` sits next to the `wine` in use the launcher drives CrossOver through its own options instead:

- `--bottle <path>` names the bottle by absolute path. A path that does not exist yet, or is an empty directory, is created with `cxbottle --create --template win10_64`; a directory that holds other files is refused.
- `CX_BOTTLE=<name>` selects an existing bottle by name, looked up in `CX_BOTTLE_PATH` (default `~/Library/Application Support/CrossOver/Bottles`); an absolute path works too. `--bottle` wins when both are given.
- With neither, CrossOver's `default` bottle is used, and the DLLs are staged only once it exists.

The game then starts as `wine --bottle <bottle> --dll <overrides> -- <args>`: `--bottle` is left out for the default bottle, and the caller's `WINEDLLOVERRIDES` stays in `--dll`.
