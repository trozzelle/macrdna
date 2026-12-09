# App Recipes

Recipes build third-party applications against an installed macrdna SDK prefix. They are opt-in: `make` and `./install.sh` never build them, and core tests never need them.

## Isolation contract

Every recipe under `recipes/<app>/`:

- consumes only the installed prefix (`share/vulkan/icd.d/radeon_icd.json`, `lib/libmlg_drm.dylib`, `lib/pkgconfig/`, `bin/macrdna`). It never reads the macrdna source or build tree;
- keeps its upstream checkout in `~/.cache/macrdna/src/<app>` (override with `MACRDNA_APP_SRC_DIR`);
- installs binaries only into `<prefix>/apps/<app>/bin/`, so `macrdna app remove <app>` leaves the SDK intact;
- pins upstream to an exact commit.

Each recipe provides `install.sh` and `run.sh`. `install.sh` accepts `--prefix <dir>` (default `$MACRDNA_HOME` or `~/.local/macrdna`), `--reconfigure`, `--dry-run` (validates the SDK prefix and prints the plan), and `--help`. Installed copies live in `<prefix>/libexec/macrdna/recipes/<app>/`.

## CLI

```sh
macrdna app list                      # llama, sd, loom with installed / not installed
macrdna app install <app>
macrdna app run|serve|bench <app> [args...]
macrdna app remove <app>
```

Running an app that is not installed fails with `macrdna app install <app>`.

## `llama` (llama.cpp)

- **Pin:** `b11379` (`1537a0a8b2f8711d840878b0a0677ab2213c882c`) plus `recipes/llama/patches/sched-staged-inputs.patch`, which queues small per-token inputs in the backend stream instead of one blocking Vulkan submit each, avoiding round trips over Thunderbolt.
- **Build:** `-DGGML_VULKAN=ON -DGGML_METAL=ON -DLLAMA_BUILD_SERVER=ON -DLLAMA_BUILD_TESTS=ON`. `--vulkan-only` builds with `-DGGML_METAL=OFF`.
- **Installs:** `llama-server`, `llama-cli`, `llama-completion`, `llama-bench`, `test-backend-ops`, `test-backend-sched-inputs`.
- **Needs:** git, cmake, Homebrew `vulkan-loader`, `vulkan-headers`, and `shaderc` (or `VULKAN_SDK`), and the RADV runtime in the prefix.

```sh
macrdna app install llama
macrdna app bench llama --model model.gguf                           # AMD GPU only: -dev Vulkan0
macrdna app serve llama --model model.gguf -- --port 8080 -c 8192
recipes/llama/run.sh bench --dev Vulkan0,MTL0 --ts 3,1 -m model.gguf # AMD GPU + Apple GPU, layer split
recipes/llama/run.sh test-ops                                        # backend op tests on the AMD GPU
```

`--dev Vulkan0,MTL0` runs both GPUs in one process with `-sm layer`; `--ts <amd>,<mac>` sets the split. Every tool runs through `macrdna exec vulkan`, so only the RADV ICD is visible to the Vulkan loader.

## `sd` (stable-diffusion.cpp)

- **Pin:** `master-1203-da1c031` (`da1c031c0b1b0d3c4ee1a8fdfaa124be8eb8c723`).
- **Build:** `-DSD_VULKAN=ON -DSD_METAL=OFF -DSD_OPENSSL=OFF -DSD_SERVER_BUILD_FRONTEND=OFF` against Homebrew `vulkan-loader`, `vulkan-headers`, and `shaderc` (or `VULKAN_SDK`).
- **Installs:** `sd-cli`, plus `sd-server` when the pinned commit builds it.

```sh
macrdna app install sd
macrdna app run sd -- -m model.safetensors -p "a lighthouse at dusk" -o out.png
```

## `loom` (ROCm/hrx-system `loom-serve`)

- **Pin:** `ROCm/hrx-system` at `5fbb30ba847ffadf872e3f2fe527ad4f36f69180` with `patches/hrx-system/macrdna-macos-arm64.patch` (found in `<prefix>/share/macrdna/patches/hrx-system`, the source tree, or `MACRDNA_HRX_PATCH`).
- **Build:** `-DLOOM_BUILD=ON`, linked against `<prefix>/lib/libmlg_drm.dylib` and its UAPI headers (override with `MACRDNA_LIBDRM_MLG_DIR`). `loom-serve` embeds a dashboard built with `pnpm@10.30.3`, installed inside the recipe's own tool directory; Node is needed only for this recipe.
- **Installs:** `amdf-info`, `loom-serve`.

```sh
macrdna app install loom
macrdna app run loom -- amdf-info
macrdna app serve loom -- --model=/path/to/loom-model --preset=chat-r9700
```

## Prerequisites and tips

- The daemon must be running (`macrdna setup`, `macrdna daemon`, or `macrdna service install`); check with `macrdna doctor`.
- Wrap long AMD GPU jobs with `macrdna gpu run --device amd -- ...` so managed model-server agents yield first.
- Recipe builds download and compile large upstream trees. Budget time and disk accordingly; use `--dry-run` first.
- Recipes are verified offline by `tests/test_recipes_offline.sh` (syntax, `--help`, prefix validation, isolation). Live runs on hardware are separate.
