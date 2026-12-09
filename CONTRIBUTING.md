# Contributing to macrdna

Thanks for your interest in contributing.

## Before you start

- [CONTEXT.md](CONTEXT.md): terminology, component boundaries, and invariants.
- [AGENTS.md](AGENTS.md): engineering standards, verification discipline, and PR review workflow.
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md): how the daemon, transports, and SDK fit together.
- [docs/adr/0001-uniform-slab-bundle-wire-v2.md](docs/adr/0001-uniform-slab-bundle-wire-v2.md), [0002-amd-safe-multi-device-selection.md](docs/adr/0002-amd-safe-multi-device-selection.md), [0003-opt-in-recipe-isolation.md](docs/adr/0003-opt-in-recipe-isolation.md): architectural decision records.
- [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md): community standards.

## Development setup

macrdna targets Apple Silicon (`arm64`) on macOS 15.0 or newer with **SIP enabled**.

- **Offline work** (most changes) needs only Xcode Command Line Tools, `git`, `python3`, and, for the SDK consumer test, Homebrew `cmake` and `pkg-config`. No GPU or `TinyGPU.app` is required to build or run the offline test suites.
- **Hardware work** also needs a supported AMD GPU over Thunderbolt, the stock `TinyGPU.app`, and (for HIP and Vulkan) Homebrew `llvm@22`, `lld@22`, `cmake`, `ninja`, `meson`, `pkg-config`, `glslang`, and `python`.

## Build and test

```sh
make -j"$(sysctl -n hw.ncpu)" all macrdna hsa  # daemon, probe, stat, DRM transports, Metal fabric, HSA, CLI
make test-asan                              # ASan/UBSan offline suite (no GPU needed)
make coverage                               # llvm-cov offline coverage report (build/cov/)
bash tests/test_sdk_consumer.sh             # relocatable prefix, pkg-config, CMake consumers
make test-macrdna-install                   # installer, packaging, and release tooling
bash tests/test_recipes_offline.sh          # recipe contracts
make lint                                   # shellcheck, ruff, actionlint, and lychee
make format-check                           # clang-format (changed C/C++ lines) and ruff format
make fuzz FUZZ_SECONDS=10                   # libFuzzer + ASan/UBSan smoke run (requires Homebrew llvm)
```

The first build fetches the pinned `third_party/mac_linuxgpu` checkout. CI runs the build and test steps on `macos-15`, and `make lint`, `make format-check`, PR title validation, and a libFuzzer smoke run on `ubuntu-24.04`.

To run the local lint, format, and fuzz targets (`make lint`, `make format`, `make format-check`, `make fuzz`), install `shellcheck`, `actionlint`, `ruff`, `lychee`, and `clang-format` / `clang` with libFuzzer (included with Homebrew `llvm@22`). An opt-in `.pre-commit-config.yaml` is also provided (`pre-commit install`).

`packaging/homebrew/macrdna.rb.in` is the Homebrew formula template; release tooling renders `macrdna.rb` with `scripts/render-homebrew-formula.sh`.

## Pull requests

1. Branch from `main` (`feat/<topic>`, `fix/<topic>`, `docs/<topic>`, and so on); do not commit to `main`.
2. Use Conventional Commits for commits and PR titles: `<type>(<scope>): <summary>`.
3. Code must compile cleanly with `-Wall -Wextra -Werror` and pass the offline tests above.
4. **State verification honestly.** In every code PR, list each affected surface as **`verified`** (with the exact commands or hardware used) or **`unrun`**, for example `offline: verified | R9700 live: unrun`. Never claim hardware results without output from the hardware. Say which GPU model you used.
5. Keep `third_party/mac_linuxgpu` unmodified; route build adjustments through `mk/macrdna_lib.mk` or macrdna's own `src/`.
6. Keep commits and docs product-only: no local filesystem paths, hostnames, or scratch notes.

## Licensing

By contributing you agree your contributions are licensed under the repository's [MIT License](LICENSE). See [LICENSES/THIRD_PARTY_LICENSES.md](LICENSES/THIRD_PARTY_LICENSES.md) for the upstream components and their license boundaries.
