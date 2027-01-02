# AGENTS.md: macrdna Engineering Guide

macrdna is a zero-SIP userspace AMD RDNA GPU driver, multi-runtime SDK, and opt-in app recipe kit for Apple Silicon Macs over Thunderbolt. Read [CONTEXT.md](CONTEXT.md) for terminology and [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for the design.

## Invariants

1. **SIP stays enabled.** No kernel extension, no custom DriverKit extension. Never modify, re-sign, or fork `TinyGPU.app` (`TeamIdentifier=9YG3G8543N`).
2. **Never kill a DriverKit extension process** (`IOPCIFamily` panic risk). Restarting `macrdnad` is always safe.
3. **Keep `third_party/mac_linuxgpu` unmodified.** It is built into `build-macrdna/libmacamgdu-macrdna.a` through `mk/macrdna_lib.mk` (`-DLINUXU_DEXT_DK=1`, `EMBED_FIRMWARE := 0`, without the DriverKit-libc stubs `linuxu/src/shims/dext_*.c`). Adjust the build in `mk/` or `src/`, never upstream.
4. **Thunderbolt DPM rule.** `PP_PCIE_DPM_MASK` (`0x4`) stays cleared by default so SMU initialization cannot retrain the tunneled link.
5. **AMD-only device handling.** Scan with read-only config reads, select vendor `0x1002`, and only then reset or map. Never reset a non-AMD device.
6. **Stock `TinyGPU.app` limits shape the design.** No DMA unmap (so all GTT memory comes from the DART slab pool), no MSI-X (so the interrupt ring is polled), 16 KiB pages, 256 MiB BAR0, no PCIe atomics.
7. **Wire v2 compatibility.** Preserve header-aligned `SCM_RIGHTS`, the Slab Bundle prefix, extent coalescing, the Linux errno table, magic `0x4D52444E`, and the 376-byte telemetry layout with `gfx_target_version` first in `reserved_tail`.
8. **Recipe isolation.** Recipes consume only the installed prefix, are never built by default, and install only into `<prefix>/apps/<app>/`.
9. **Naming.** Public symbols, headers, env vars, paths, and LaunchAgent labels use `macrdna` / `MACRDNA_*` / `com.macrdna.*`. Keep docs and scripts product-only: no local paths, hostnames, or scratch notes.

## Layout

| Path | Contents |
| --- | --- |
| `src/` | C11 core (slab pool, BAR trap, firmware, KFD sysfs, Wire v2, bridge, daemon, power), transports, Metal fabric |
| `src/cli/` | C++20 `macrdna` CLI |
| `mk/`, `Makefile` | Build, ASan suite, prefix targets |
| `scripts/` | Upstream fetchers, runtime builders, `install-prefix.sh`, release and packaging tools |
| `patches/` | Staged `mac_linuxgpu` (`0001..0005`) and Mesa RADV (`0001..0008`) patches |
| `recipes/` | Opt-in `llama`, `sd`, `loom`, `gaming` |
| `docs/adr/` | Architectural Decision Records for Wire v2, AMD-safe device selection, and recipe isolation |
| `packaging/` | `launchd` template, Hardened Runtime entitlements, macOS `.pkg` templates, Homebrew formula template, CMake config template |
| `tests/` | Offline unit and ASan tests, SDK consumer, installer, and recipe tests |

## Verification discipline

- Every target compiles with `-Wall -Wextra -Werror`; every offline test runs under ASan/UBSan (`make test-asan`).
- Run `bash tests/test_sdk_consumer.sh`, `make test-macrdna-install`, and `bash tests/test_recipes_offline.sh` when touching the SDK, installers, or recipes.
- Report each affected surface as **`verified`** (commands and hardware) or **`unrun`**. Unrun is never implied passed. Never claim hardware results without output from the hardware, and name the GPU model.
- Always render benchmark results and performance numbers in Markdown tables (not inline prose) in responses for human readability.
- Hardware-verified: AMD Radeon AI PRO R9700 (`1002:7551`, `gfx1201`). Everything else RDNA 3/4 is experimental.

## GPU coordination

Use `macrdna gpu run --device <metal|amd|both> -- <cmd...>` (state in `~/.cache/macrdna/gpu`) to serialize live GPU tests across terminals and worktrees. Never kill unmanaged GPU processes or `macrdnad`.

## Git & PR Review Workflow

- **Branching & commits:** Base branch is `main`. Never commit directly to `main`; branch with typed names (`feat/<topic>`, `fix/<topic>`, `refactor/<topic>`, `test/<topic>`, `docs/<topic>`), use Conventional Commits (`<type>(<scope>): <summary>`), keep commits focused, and never commit build output, `third_party/`, or machine-specific notes (keep local notes under `.superpowers/` excluded via `.git/info/exclude`).
- **Feature splitting:** Split non-trivial features along contract seams into small, self-contained PRs (`~300-800 LOC`) touching disjoint files, each compiling cleanly (`-Wall -Wextra -Werror`) and passing offline tests standalone.
- **Product-only prose:** PR descriptions, review comments, committed documentation, and commit messages describe changes and verification in product terms only (no local filesystem paths, personal hostnames, scratch links, or tooling traces).
- **Mandatory PR review, remediation & merge gate:**
  1. **Round 1 review (read-only):** Open the PR without merging, run a formal code and security review scoped to `git diff <base>...<head>`, and post findings on GitHub (`gh pr review <N> --comment`). If Round 1 finds **zero Critical and zero High** issues and no remediation commits are required, Round 2 may be skipped; proceed to explicit merge approval.
  2. **Remediation & summary:** Fix all valid findings (justifying any declined suggestion with evidence), re-verify offline tests and CI, push, and post a remediation summary comment (`gh pr comment <N>`).
  3. **Round 2 re-review & explicit merge approval:** Run a Round 2 re-review confirming clean resolution and zero regressions, and post Round 2 sign-off on GitHub (`gh pr review <N> --comment`). Loop back if unresolved issues remain.
  4. **Never merge any PR into `main` without explicit maintainer go-ahead.** Merge bottom-up via `gh pr merge <N> --merge` (retargeting stacked child PRs via `gh api -X PATCH repos/{owner}/{repo}/pulls/<N> -f base=main` before deleting merged base branches).
