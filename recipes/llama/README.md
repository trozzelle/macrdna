# llama recipe — llama.cpp on the AMD GPU

Builds the pinned [llama.cpp](https://github.com/ggml-org/llama.cpp) **b11379**
(`1537a0a8b2f8711d840878b0a0677ab2213c882c`) with its Vulkan backend (running on
the AMD GPU through the macrdna RADV ICD) and its Metal backend, and installs the
tools into `<prefix>/apps/llama/bin/`.

The recipe uses only an installed macrdna SDK prefix (`~/.local/macrdna` by
default, or `$MACRDNA_HOME`). It never reads a macrdna source or build tree, and
nothing outside `<prefix>/apps/llama/` and the source checkout is written.

## Patch

`patches/sched-staged-inputs.patch` is applied to the checkout. The scheduler
used to copy every graph input with a blocking write, which on Vulkan without
host-visible VRAM meant one queue submission, fence wait and fence reset per
input (six per decoded token on Qwen3.6 27B). With the patch the inputs are
staged in host memory and queued in the backend stream, and `ggml_vk_synchronize`
no longer submits an empty command buffer to signal its fence. This removes
blocking round trips over Thunderbolt.

## Install

```sh
macrdna app install llama                 # through the CLI
recipes/llama/install.sh --prefix ~/.local/macrdna
recipes/llama/install.sh --dry-run        # validate the SDK, print the plan
recipes/llama/install.sh --vulkan-only    # -DGGML_METAL=OFF
recipes/llama/install.sh --reconfigure    # run CMake configuration again
```

| Option | Meaning |
|---|---|
| `--prefix <dir>` | SDK prefix (default `$MACRDNA_HOME`, else `~/.local/macrdna`) |
| `--vulkan-only` | build without Metal |
| `--reconfigure` | re-run the CMake configuration |
| `--dry-run` | check `share/vulkan/icd.d/radeon_icd.json`, print pins, flags and destinations, change nothing |
| `-h`, `--help` | usage |

The source checkout lives in `${MACRDNA_APP_SRC_DIR:-~/.cache/macrdna/src/llama}`.
Build flags: `-DGGML_VULKAN=ON -DGGML_METAL=ON -DLLAMA_BUILD_SERVER=ON
-DLLAMA_BUILD_TESTS=ON`.

Needs `git`, `cmake`, and Homebrew `vulkan-loader`, `vulkan-headers` and
`shaderc` (or a LunarG SDK via `VULKAN_SDK`).

Installed tools: `llama-server`, `llama-cli`, `llama-completion`, `llama-bench`,
`test-backend-ops`, `test-backend-sched-inputs`.

## Run

`run.sh` starts the tools through `<prefix>/bin/macrdna exec vulkan`.

```sh
# AMD GPU only (-dev Vulkan0)
recipes/llama/run.sh bench -m model.gguf
recipes/llama/run.sh serve -m model.gguf -- --port 8080 -c 8192
recipes/llama/run.sh run   -m model.gguf -- -p "Hello" -n 64

# Apple Silicon + AMD in one process (-dev Vulkan0,MTL0 -sm layer -ts <amd>,<mac>)
recipes/llama/run.sh bench --hetero --ts 3,1 -m model.gguf
recipes/llama/run.sh serve --dev Vulkan0,MTL0 --ts 3,1 -m model.gguf

# Backend checks
recipes/llama/run.sh test-ops            # ADD, MUL_MAT, test-backend-sched-inputs
recipes/llama/run.sh test-ops -o MUL_MAT # only test-backend-ops test -o MUL_MAT
```

| Mode | Tool |
|---|---|
| `run` | `llama-cli` |
| `serve` | `llama-server` |
| `bench` | `llama-bench` |
| `test-ops` | `test-backend-ops`, `test-backend-sched-inputs` |

`--dev` (default `Vulkan0`), `--hetero` (`Vulkan0,MTL0`), `--ts`, `--ngl`
(default 99) and `-m/--model` are handled by `run.sh`; everything else, and
everything after `--`, goes to the tool. `--dry-run` prints the command. With
more than one device `-sm layer` is added automatically.

Without `--prefix`, `run.sh` uses `$MACRDNA_HOME`, then the prefix it is
installed in (`<prefix>/libexec/macrdna/recipes/llama/`), then
`~/.local/macrdna`.

## Remove

`macrdna app remove llama` deletes `<prefix>/apps/llama/`. The source checkout in
`~/.cache/macrdna/src/llama` is left for a quick rebuild.
