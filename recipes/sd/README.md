# sd recipe — stable-diffusion.cpp on the AMD GPU

Builds [stable-diffusion.cpp](https://github.com/leejet/stable-diffusion.cpp)
**master-1203-da1c031** (`da1c031c0b1b0d3c4ee1a8fdfaa124be8eb8c723`) with its
Vulkan backend and installs `sd-cli` (and `sd-server` when the pinned commit
builds it) into `<prefix>/apps/sd/bin/`. Execution goes through the MacRDNA RADV
ICD.

The recipe uses only an installed MacRDNA SDK prefix (`~/.local/macrdna` by
default, or `$MACRDNA_HOME`). It never reads a MacRDNA source or build tree.

## Install

```sh
macrdna app install sd                    # through the CLI
recipes/sd/install.sh --prefix ~/.local/macrdna
recipes/sd/install.sh --dry-run           # validate the SDK, print the plan
recipes/sd/install.sh --reconfigure       # run CMake configuration again
```

| Option | Meaning |
|---|---|
| `--prefix <dir>` | SDK prefix (default `$MACRDNA_HOME`, else `~/.local/macrdna`) |
| `--reconfigure` | re-run the CMake configuration |
| `--dry-run` | check `share/vulkan/icd.d/radeon_icd.json`, print pins, flags and destinations, change nothing |
| `-h`, `--help` | usage |

The source checkout lives in `${MACRDNA_APP_SRC_DIR:-~/.cache/macrdna/src/sd}`.
Only the `ggml`, `libwebp` and `libwebm` submodules are fetched. Build flags:
`-DSD_VULKAN=ON -DSD_METAL=OFF -DSD_OPENSSL=OFF -DSD_SERVER_BUILD_FRONTEND=OFF`
(no TLS model downloads and no pnpm-built web UI; fetch models yourself).

Needs `git`, `cmake`, and Homebrew `vulkan-loader`, `vulkan-headers` and
`shaderc` (or a LunarG SDK via `VULKAN_SDK`).

## Run

`run.sh` starts the tools through `<prefix>/bin/macrdna exec vulkan`.

```sh
recipes/sd/run.sh run -- -m model.safetensors -p "a lighthouse at dusk" -o out.png
recipes/sd/run.sh serve -- -m model.safetensors --listen-port 1234
recipes/sd/run.sh --dry-run run -- -m model.safetensors -p test
```

| Mode | Tool |
|---|---|
| `run` (also `cli`) | `sd-cli` |
| `serve` | `sd-server` |

Everything after the mode goes to the tool unchanged. Without `--prefix`,
`run.sh` uses `$MACRDNA_HOME`, then the prefix it is installed in
(`<prefix>/libexec/macrdna/recipes/sd/`), then `~/.local/macrdna`.

## Remove

`macrdna app remove sd` deletes `<prefix>/apps/sd/`. The source checkout in
`~/.cache/macrdna/src/sd` is left for a quick rebuild.
