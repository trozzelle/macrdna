# ADR 0003: Opt-In Recipe Isolation Contract

Status: accepted

## Context

End users want turnkey ways to run popular GPU workloads (`llama.cpp`, `stable-diffusion.cpp`, `loom-serve`) on `macrdna` without bundling large third-party application repositories, patches, or build toolchains into the core driver and SDK distribution. Tightly coupling third-party apps to the `macrdna` build tree would slow CI, bloat release archives, complicate third-party licensing, and make `macrdna`'s SDK contract harder to verify independently.

## Decision

Every application recipe under `recipes/<app>/` (`llama`, `sd`, `loom`) must obey four strict isolation boundaries:

1. **Opt-in only:** Core `make` targets, `./install.sh`, and prebuilt release archives never build or bundle third-party recipe binaries. Users explicitly opt in via `macrdna app install <app>` (or `recipes/<app>/install.sh`).
2. **Prefix-only consumption:** Recipes consume exclusively the installed SDK prefix (`bin/macrdna`, `lib/libmlg_drm.dylib`, `lib/pkgconfig/`, `share/vulkan/icd.d/radeon_icd.json`) and never read from the `macrdna` source or `build/` directories. Installed recipe scripts live under `<prefix>/libexec/macrdna/recipes/<app>/` so prebuilt/Homebrew users can install recipes without cloning `macrdna`.
3. **Isolated source & install paths:** Recipes pin upstream repositories to exact commits, keep checkouts in `~/.cache/macrdna/src/<app>` (overridable via `MACRDNA_APP_SRC_DIR`), and install binaries strictly under `<prefix>/apps/<app>/bin/`.
4. **Clean removal & offline contract testing:** Removing `<prefix>/apps/<app>/` (`macrdna app remove <app>`) leaves the SDK prefix completely intact. Every recipe implements `--prefix`, `--reconfigure`, `--dry-run`, and `--help`, verified offline without network or GPU access in `tests/test_recipes_offline.sh`.

## Consequences

- `macrdna` releases stay compact, cleanly licensed, and focused on the driver and SDK.
- Recipes double as live external-consumer tests of `macrdna`'s relocatable SDK contract.
- Upstream app updates are decoupled from driver releases and can be pinned, patched, or removed per recipe without affecting other apps or the SDK.
