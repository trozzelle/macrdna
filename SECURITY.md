# Security Policy

## Supported versions

| Version | Supported |
| --- | --- |
| `0.2.x` (latest release) | Yes |
| `< 0.2.0` | No |

Security fixes land on `main` and the latest tagged `0.x` release.

## Reporting a vulnerability

Please **do not** open a public issue. Report privately through **GitHub Security Advisories** (Security > Advisories > Report a vulnerability) and include:

- what the issue is and its impact;
- reproduction steps or the affected file and function;
- macOS version, Mac model, GPU model, and whether `macrdnad` or `TinyGPU.app` is involved.

We aim to acknowledge reports within 72 hours and to coordinate a fix and advisory before public disclosure.

## Security model

macrdna runs entirely in userspace with SIP enabled.

### `macrdnad`

- **Single GPU owner.** An exclusive `flock` on `$MACRDNA_LOCK_PATH` (default `~/.cache/macrdna/macrdnad.lock` in a `0700` directory, falling back to `/tmp/macrdnad-<uid>.lock`) is taken before the hardware is opened. The file is opened `O_CLOEXEC | O_NOFOLLOW` and must be a regular, single-link file owned by the caller.
- **Client authentication.** The socket (default `/tmp/macrdnad.sock`) is created with mode `0600`, stale sockets owned by another UID are not unlinked, every accepted connection's peer UID is checked with `getpeereid()`, and concurrent clients are capped at 128.
- **Shared Macs.** Set `MACRDNA_SOCKET` to a path inside a private `0700` directory so another local account cannot pre-create `/tmp/macrdnad.sock`.
- **Power config.** `power.json` is written atomically with mode `0600`, size-limited, and symlinks at its path are refused.
- **Wire parsing.** Frames are length-bounded (20 MiB payload, 16 slabs, 4096 mmap extents) and validated before use.

### `TinyGPU.app`

macrdna never modifies, re-signs, or forks `TinyGPU.app`. `macrdna setup`, `macrdna runtime install tinygpu`, and `./install.sh` verify a pinned SHA-256 of the download and Apple's signature (`codesign --verify --deep --strict` and `TeamIdentifier=9YG3G8543N`) before installing, and refuse to proceed on any mismatch. Never kill the DriverKit process directly (`IOPCIFamily` kernel panic risk); restarting `macrdnad` is safe.

### Supply chain

Upstream sources and artifacts are pinned to commits or hashes: `mac_linuxgpu`, `ROCm/hrx-system`, the ROCm sysroot packages, `linux-firmware`, Mesa, and recipe upstreams. Official GitHub Release `.pkg` installers and release archives are Developer ID signed and Apple notarized, and the release installer verifies archives against `SHA256SUMS` before extracting. Recipes build third-party code from source on your machine; review what you install.

### Scope notes

- Anything that can connect to `macrdnad` as your user can use the GPU and its DMA memory. Treat the socket like a device node.
- Power and fan changes can damage hardware if misused; see [docs/HARDWARE.md](docs/HARDWARE.md).
