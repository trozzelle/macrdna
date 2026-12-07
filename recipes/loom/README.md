# loom recipe — loom-serve and amdf-info on the AMD GPU

Builds `amdf-info` and `loom-serve` from the pinned
[ROCm/hrx-system](https://github.com/ROCm/hrx-system) commit
`5fbb30ba847ffadf872e3f2fe527ad4f36f69180` (patched for macOS arm64 with
`patches/hrx-system/macrdna-macos-arm64.patch`) against the SDK's
`libmlg_drm.dylib`, and installs them into `<prefix>/apps/loom/bin/`.

The recipe uses only an installed MacRDNA SDK prefix (`~/.local/macrdna` by
default, or `$MACRDNA_HOME`). It never reads a MacRDNA source or build tree.

Node.js and pnpm are needed only here, never by the core SDK build:
`loom-serve` embeds a web dashboard built with pnpm, so the recipe installs
`pnpm@10.30.3` into `<checkout>/.macrdna-tools/` and points pnpm's store, cache
and state there. Nothing global is touched.

## Install

```sh
macrdna app install loom                  # through the CLI
recipes/loom/install.sh --prefix ~/.local/macrdna
recipes/loom/install.sh --dry-run         # validate the SDK, print the plan
recipes/loom/install.sh --reconfigure     # run CMake configuration again
```

| Option | Meaning |
|---|---|
| `--prefix <dir>` | SDK prefix (default `$MACRDNA_HOME`, else `~/.local/macrdna`) |
| `--reconfigure` | re-run the CMake configuration |
| `--dry-run` | check `lib/libmlg_drm.dylib`, print pins, flags and destinations, change nothing |
| `-h`, `--help` | usage |

| Variable | Meaning |
|---|---|
| `MACRDNA_APP_SRC_DIR` | hrx-system checkout (default `~/.cache/macrdna/src/loom`) |
| `MACRDNA_LIBDRM_MLG_DIR` | prefix holding `lib/libmlg_drm.dylib` and `include/macrdna-uapi` (default: the SDK prefix) |
| `MACRDNA_HRX_PATCH` | path to `macrdna-macos-arm64.patch` (default: `<prefix>/share/macrdna/patches/hrx-system/`, then the MacRDNA tree this recipe ships in) |

Needs `git`, `cmake`, `ninja`, `python3` and Node.js with npm
(`brew install cmake ninja node`). Build flags: `-DLOOM_BUILD=ON` with the AMD
HAL driver enabled and `-DMACRDNA_LIBDRM_MLG_DIR=<libdrm prefix>`. Shared
libraries the binaries need from the build tree are copied next to them in
`<prefix>/apps/loom/bin/`.

## Run

`run.sh` starts the tools through `<prefix>/bin/macrdna exec drm`, which exports
the daemon socket and library paths.

```sh
recipes/loom/run.sh info                               # amdf-info --activate --details
recipes/loom/run.sh serve --model ./my-loom-model      # loom-serve
recipes/loom/run.sh serve --model ./my-loom-model -- --port=8080
recipes/loom/run.sh run amdf-info --activate           # any installed tool
```

`serve` adds `--device=amdgpu://?completion_spin_ns=4294967295` and
`--pool_backing=fixed` unless you pass your own `--device` or `--pool_backing`.
Use `--dry-run` to print the command. Without `--prefix`, `run.sh` uses
`$MACRDNA_HOME`, then the prefix it is installed in
(`<prefix>/libexec/macrdna/recipes/loom/`), then `~/.local/macrdna`.

## Remove

`macrdna app remove loom` deletes `<prefix>/apps/loom/`. The source checkout in
`~/.cache/macrdna/src/loom` (including the local pnpm) is left for a quick
rebuild.
