# CLI Reference

macrdna ships four user-facing executables:

| Executable | Location in the prefix | Purpose |
| --- | --- | --- |
| `macrdna` | `bin/macrdna` | Unified CLI: daemon, diagnostics, power, services, runtimes, SDK helpers, opt-in apps |
| `macrdna-stat` | `bin/macrdna-stat` | Dependency-free telemetry client for `macrdnad` |
| `macrdna-hipcc` | `bin/macrdna-hipcc` | HIP device-code compiler driver (`.hip` → `.hsaco`) |
| `macrdnad` | `libexec/macrdna/macrdnad` | The userspace driver daemon (normally started through `macrdna daemon` or `macrdna service`) |

`macrdna-probe` (`libexec/macrdna/macrdna-probe`) is a one-shot bring-up diagnostic.

Run `macrdna --help` or `macrdna <command> --help` for the full option list of your build.

## `macrdna` commands

| Command | Summary |
| --- | --- |
| `setup` | Guided first-run setup: TinyGPU.app, DriverKit approval, GPU check, LaunchAgent |
| `uninstall` | Remove macrdna cleanly (.pkg, Homebrew guidance, or prefix install) |
| `daemon` | Run `macrdnad` in the foreground |
| `status`, `stat` | Live GPU telemetry from `macrdnad` |
| `doctor` | Check the host and report problems with remediation |
| `power` | Show or change the power cap and fan/acoustic limits |
| `service` | Manage the `com.macrdna.macrdnad` LaunchAgent |
| `logs` | Show or follow service logs |
| `gpu` | Coordinate Apple GPU and AMD GPU workloads |
| `runtime` | Install, list, or remove optional runtimes |
| `hipcc` | Compile HIP device code |
| `exec` | Run a command with a GPU runtime environment configured |
| `sdk` | Inspect SDK paths/status and manage Vulkan ICD & `sdk.json` auto-discovery |
| `app` | Manage opt-in applications (`llama`, `sd`, `loom`) |
| `version` | Print version and build ID (`--json` for machine output) |

### First-run setup

```sh
macrdna setup [--yes] [--no-service] [--no-wait] [--no-register] [--wait-secs N] [--socket PATH]
```

`macrdna setup` verifies the Apple Silicon host and prefix, installs stock Apple-signed `TinyGPU.app` if missing, opens macOS System Settings to Driver Extensions and polls until `org.tinygrad.tinygpu.driver2` is approved, checks Thunderbolt AMD GPU visibility, registers `~/.config/macrdna/sdk.json` and Vulkan auto-discovery (unless `--no-register` is passed), and optionally installs and verifies the `com.macrdna.macrdnad` LaunchAgent. Safe to re-run at any time.

### Uninstall

```sh
macrdna uninstall [--yes] [--purge] [--dry-run]
```

`macrdna uninstall` detects how `macrdna` was installed:
- **macOS `.pkg` (`/opt/macrdna`):** stops and removes `com.macrdna.macrdnad`, unregisters user and `.pkg` discovery files (`/usr/local/share/vulkan/icd.d/macrdna_radeon_icd.json`, `/usr/local/lib/pkgconfig/macrdna-*.pc`, `/usr/local/lib/cmake/macrdna`, `/Library/Application Support/macrdna/sdk.json`), removes `/opt/macrdna` and `/etc/paths.d/macrdna`, and forgets the `com.macrdna.pkg.core` receipt.
- **Prefix install (`install.sh`):** stops and removes `com.macrdna.macrdnad`, removes `~/.config/macrdna/sdk.json` and `~/.local/share/vulkan/icd.d/macrdna_radeon_icd.json` owned by the prefix, removes `~/.local/bin` symlinks pointing into the prefix, and deletes the prefix directory.
- **Homebrew:** prints `macrdna service uninstall` and `brew uninstall macrdna` without touching the Homebrew Cellar directly.

Pass `--purge` to also delete `~/.config/macrdna`, `~/.cache/macrdna`, and `~/Library/Logs/macrdna`, or `--dry-run` to preview without modifying files. `TinyGPU.app` is never removed automatically.

### Daemon and telemetry

```sh
macrdna daemon [--device <spec>] [--socket <path>] [--power-limit <W>] [--no-overdrive]
macrdna status [--json] [--watch [SEC]]
macrdna doctor [--json]
macrdna logs [-f]
```

`macrdna doctor` checks SIP, the `TinyGPU.app` signature (`TeamIdentifier=9YG3G8543N`), the PCIe/Thunderbolt topology from `ioreg` (reporting AMD `0x1002` devices and any co-attached non-AMD cards), the firmware directory, installed runtimes, `macrdnad` health, and Vulkan/SDK auto-discovery registrations (`vulkan_discovery`, including duplicate ICD detection). It classifies the attached GPU as hardware-verified (R9700) or experimental.

### `macrdnad` options

| Option | Meaning |
| --- | --- |
| `--socket PATH` | Unix socket path (default `$MACRDNA_SOCKET`, else `/tmp/macrdnad.sock`) |
| `--device SEL` | `auto`, `index:N`, or `pci:1002:XXXX` (default `$MACRDNA_DEVICE`, else `auto`) |
| `--reset` / `--no-reset` | Reset the GPU on open (default: reset) |
| `--slabs N`, `--max-slabs M`, `--slab-mib S` | DART slab pool: initial count, maximum count, slab size in MiB (default `8`, `16`, `64`) |
| `--irq-poll-us U` | Interrupt-ring poll interval in microseconds (default `50`) |
| `--firmware-dir PATH` | External `amdgpu` firmware directory (default `$MACRDNA_FW_DIR`, else relative to the executable) |
| `--power-limit W` | Boot-time power cap override, 1–2000 W, not persisted |
| `--power-config PATH` / `--no-power-config` | `power.json` location, or disable loading and saving |
| `--no-overdrive` | Do not enable SMU OverDrive (disables fan and acoustic tuning) |
| `--version` | Print version and build ID |

### `macrdna-stat`

```sh
macrdna-stat [--socket PATH] [--json] [--gfx-target] [--watch [SEC]]
```

`--json` prints one machine-readable object, `--watch` repeats at the given interval, and `--gfx-target` prints only the live `gfx` target (for example `gfx1201`), which `macrdna-hipcc` uses when no `--offload-arch` is given.

### Power and fans

```sh
macrdna power [--json]                      # cap, limits, fan, and acoustic state
macrdna power set 250                       # cap in watts
macrdna power set quiet|balanced|full       # named presets
macrdna power set balanced --acoustic-limit 1800 --acoustic-target 1500 --fan-target-temp 80 --zero-rpm on
macrdna power set --fan-min-pwm 25 --zero-rpm on
macrdna power set --fan-curve 50:30,65:45,80:70 --zero-rpm off
macrdna power set 300 --allow-over-default  # permit a cap above the VBIOS default
macrdna power set quiet --no-save           # apply without persisting (alias: --no-persist)
macrdna power reset [target] [--no-save]    # restore VBIOS defaults
```

The three fan modes (acoustic/temperature target, `--fan-min-pwm`, `--fan-curve`) are mutually exclusive per request; `--zero-rpm on|off` combines with any of them. Settings are saved to `~/.config/macrdna/power.json` (`$MACRDNA_POWER_CONFIG`) and reapplied when `macrdnad` starts. Startup precedence is `--power-limit`, then `power.json`, then VBIOS defaults. If a VBIOS does not expose OverDrive controls, `macrdnad` logs one notice and serves read-only sensors. See [HARDWARE.md](HARDWARE.md) for thermal and PSU cautions.

### Services

```sh
macrdna service install      # write and bootstrap ~/Library/LaunchAgents/com.macrdna.macrdnad.plist
macrdna service status
macrdna service start
macrdna service stop
macrdna service restart
macrdna service logs [-f]    # ~/Library/Logs/macrdna/ (alias: macrdna logs)
macrdna service uninstall
macrdna logs [-f]            # ~/Library/Logs/macrdna/
```

The repository also contains `scripts/macrdna-service.sh`, a source-tree helper that renders `packaging/macos/com.macrdna.macrdnad.plist.in` (`render` prints it without calling `launchctl`). Keep model files used by LaunchAgents on internal storage; headless agents cannot answer the macOS permission prompt for `/Volumes/*`.

### GPU scheduling

`macrdna gpu` coordinates Apple GPU and AMD GPU workloads across terminals and worktrees with `flock(2)` leases and no extra daemon. State lives in `~/.cache/macrdna/gpu` (`$MACRDNA_GPU_STATE_DIR`).

```sh
macrdna gpu status [--json]
macrdna gpu run    --device metal|amd|both|all [--timeout SECS] [--label NAME] -- <cmd...>
macrdna gpu submit --device amd -- <cmd...>        # prints a job ID
macrdna gpu logs <job> [-f] ; macrdna gpu wait <job> ; macrdna gpu cancel <job> [--force]
macrdna gpu queue [--json]                         # running jobs and the FIFO wait queue with reservations
macrdna gpu pause|resume <metal|amd|both> [--reason TEXT]
macrdna gpu clean [--keep N] [--json]              # reap dead workers, drop finished history and logs
```

Metal and AMD jobs run in parallel; `both` (alias `all`) jobs reserve whichever GPU frees first in strict FIFO order so single-GPU bursts cannot starve them. Jobs on `amd` yield managed LaunchAgents (`com.macrdna.llama-server`, `com.macrdna.loom-serve`) before running and restore them when the AMD queue drains (`--no-yield` opts out).

### Runtimes

```sh
macrdna runtime list
macrdna runtime install tinygpu      # pinned Apple-signed TinyGPU.app: SHA-256 + codesign + TeamIdentifier
macrdna runtime install hip radv hsa
macrdna runtime install firmware-all # full RDNA 3/4 amdgpu firmware set
macrdna runtime remove hip
```

`tinygpu` installs to `/Applications/TinyGPU.app` (or `$MACRDNA_TINYGPU_APP`) and prints the DriverKit approval step if macOS asks for it. It is not removed by `runtime remove` because it is a system extension. `firmware-all` is also self-contained (no source checkout required): it sparse-clones the pinned `linux-firmware` commit, verifies the locked SHA-256 entries, and installs into `$XDG_DATA_HOME/macrdna/firmware/amdgpu/` (default `~/.local/share/macrdna/firmware/amdgpu/`), where `macrdnad` loads it ahead of the bundled prefix firmware and across package upgrades.

### Compile and run

```sh
macrdna hipcc --genco --offload-arch=gfx1201 -o kernel.hsaco kernel.hip
macrdna exec vulkan -- vulkaninfo --summary
macrdna exec hip -- ./your-hip-app
macrdna exec hsa -- ./your-hsa-app
macrdna exec drm -- ./your-drm-app
```

`macrdna hipcc` resolves the target ISA in this order: an explicit `--offload-arch`, then `$MACRDNA_OFFLOAD_ARCH`, then the live `macrdnad` (`macrdna-stat --gfx-target`). It needs an AMDGPU-capable LLVM and LLD (Homebrew `llvm@22` and `lld@22`, or `llvm` and `lld`; override with `MACRDNA_CLANG` and `MACRDNA_LLD_BIN`) and the ROCm 7.0 header and bitcode sysroot (`MACRDNA_ROCM_PATH`, `MACRDNA_DEVICE_LIB`).

`macrdna exec` locates the runtime in the prefix and exports `MACRDNA_SOCKET`, `MACRDNA_HOME`, `VK_ICD_FILENAMES` and `VK_DRIVER_FILES` (Vulkan), `MACRDNA_HIP_LIB` and `ROCM_PATH` (HIP), `MACRDNA_HSA_LIB` (HSA), and `DYLD_LIBRARY_PATH` (in installed prefixes) to the child without overwriting existing runtime variables.

### SDK helpers and apps

```sh
macrdna sdk prefix                       # print the resolved prefix
macrdna sdk env                          # POSIX exports: MACRDNA_HOME, MACRDNA_SOCKET, PKG_CONFIG_PATH, CMAKE_PREFIX_PATH, VK_ICD_FILENAMES, ROCM_PATH, MACRDNA_HIP_LIB, MACRDNA_HSA_LIB
macrdna sdk info [--json] [--socket PATH] # print resolved SDK assets, discovery status, and live daemon telemetry
macrdna sdk register [--no-vulkan] [--force] # write ~/.config/macrdna/sdk.json and user Vulkan ICD (with duplicate suppression)
macrdna sdk unregister [--all]           # remove user sdk.json and Vulkan ICD owned by this prefix

macrdna app list
macrdna app install <llama|sd|loom> [--vulkan-only] [--reconfigure]
macrdna app run|serve|bench <app> [args...]
macrdna app remove <app>
```

`macrdna app run` fails fast with `macrdna app install <app>` when the app is not installed. `remove` deletes only `<prefix>/apps/<app>`. See [RECIPES.md](RECIPES.md).

## Environment variables

| Variable | Default | Purpose |
| --- | --- | --- |
| `MACRDNA_HOME` | `~/.local/macrdna` (or installed prefix) | SDK prefix |
| `MACRDNA_SOCKET` | `/tmp/macrdnad.sock` | `macrdnad` Unix socket |
| `MACRDNA_LOCK_PATH` | `~/.cache/macrdna/macrdnad.lock` | Single-GPU lockfile |
| `MACRDNA_DEVICE` | `auto` | GPU selector (`auto`, `index:N`, `pci:1002:XXXX`) |
| `MACRDNA_FW_DIR` | user firmware dir, else prefix firmware dir | `amdgpu` firmware directory |
| `MACRDNA_POWER_CONFIG` | `~/.config/macrdna/power.json` | Persisted power settings |
| `MACRDNA_GPU_STATE_DIR` | `~/.cache/macrdna/gpu` | `macrdna gpu` lease state |
| `MACRDNA_TINYGPU_APP` | `/Applications/TinyGPU.app` | `TinyGPU.app` location |
| `MACRDNA_HIP_LIB` | `<prefix>/lib/libamdhip64.dylib` | HIP runtime library |
| `MACRDNA_HSA_LIB` | `<prefix>/lib/libhsa-runtime64.dylib` | HSA runtime library |
| `MACRDNA_ROCM_PATH` | `<prefix>/share/macrdna/rocm-sysroot/opt/rocm-7.0.0` | ROCm headers and device bitcode |
| `MACRDNA_OFFLOAD_ARCH` | live target | Default `hipcc` device ISA |
| `MACRDNA_APP_SRC_DIR` | `~/.cache/macrdna/src/<app>` | Recipe source checkouts |

## Exit status

`macrdna` commands exit `0` on success, `1` on runtime failures, and `2` on usage errors.
