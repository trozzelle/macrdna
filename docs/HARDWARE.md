# Hardware and Transport Reference

Platform constraints, supported GPUs, Thunderbolt notes, and the `TinyGPU.app` transport that macrdna uses.

## 1. Host platform

| Property | Requirement or constraint |
| --- | --- |
| Architecture | Apple Silicon (`arm64`, 16 KiB VM and DART pages) |
| macOS | 15.0 or newer |
| Interconnect | Thunderbolt (Thunderbolt 5 verified: 80 Gb/s, roughly 6 to 7 GB/s of effective PCIe Gen4 x4 bandwidth) |
| SIP | **Enabled**; no kernel extension or custom-signed DriverKit extension is used |
| PCIe atomics | Not available over Thunderbolt; the non-atomic firmware path is used |
| BAR0 aperture | 256 MiB visible VRAM (macOS has no Resizable BAR API) |
| Apple DART IOVA window | about 2,047 MiB of DMA address space per client, 16 KiB aligned |

When running as a LaunchAgent, keep model files on internal storage. A headless agent cannot answer the macOS permission prompt for `/Volumes/*`.

## 2. Supported GPUs

| GPU | PCI ID / `gfx` target | Status |
| --- | --- | --- |
| AMD Radeon AI PRO R9700 (Navi 48) | `1002:7551` / `gfx1201`; HDMI audio function `1002:ab40` | **Hardware-verified** over Thunderbolt 5 |
| Other RDNA 4 (`gfx1200`, other `gfx1201` boards) | `1002:XXXX` | Experimental / community-tested |
| RDNA 3 (`gfx1100`, `gfx1101`, `gfx1102`) | `1002:XXXX` | Experimental / community-tested |

**Hardware-verified** means the maintainers have run the stack end to end on that card. **Experimental / community-tested** means the GPU is in the family that upstream Linux `amdgpu` supports and macrdna does not special-case it, but the maintainers have not verified it. Reports (including failures) are welcome; see [CONTRIBUTING.md](../CONTRIBUTING.md).

R9700 reference: 64 compute units, 32 GB GDDR6 on a 256-bit bus (640 GB/s), 64 MB Infinity Cache. BAR roles: BAR0 is the VRAM aperture, BAR2 holds queue doorbells, BAR5 is MMIO and HDP registers.

### Firmware

`macrdnad` loads `amdgpu/*.bin` from external files at runtime; it never embeds them. The default install fetches the hash-locked set for RDNA 4 (`gfx1201`). To use another RDNA 3 or RDNA 4 board, run:

```sh
macrdna runtime install firmware-all
```

which fetches the whole pinned `amdgpu/` tree into `<prefix>/share/macrdna/firmware/amdgpu/` without rebuilding anything. The directory carries `LICENSE.amdgpu` and `WHENCE`, which must accompany any redistribution.

### Selecting a GPU

`macrdnad --device <auto|index:N|pci:1002:XXXX>` (or `MACRDNA_DEVICE`) chooses the card. `auto` takes the first AMD display or compute device. Only vendor `0x1002` devices are ever reset or mapped.

### Mixed-vendor setups

If an NVIDIA (`0x10de`) or other non-AMD card is also attached through `TinyGPU.app`, the device ordering that IOKit reports can place it first. macrdna scans every device with read-only config-space reads before any reset, selects the AMD device, and logs what it saw. If no AMD device is present it exits without resetting anything. `macrdna doctor` reports both AMD and non-AMD devices on the bus.

### `gfx` target and OverDrive

`macrdnad` reports the live `gfx` target, PCI IDs, memory sizes, and SMU limits. `macrdna hipcc` uses the target when you do not pass `--offload-arch`. If a VBIOS lacks OverDrive fan or acoustic controls, the daemon logs a single notice and serves read-only sensors.

## 3. Thunderbolt PCIe DPM constraint

`macrdnad` and `macrdna-probe` clear `PP_PCIE_DPM_MASK` (`0x4`) in `amdgpu_pp_feature_mask` by default. Leaving PCIe DPM enabled lets the SMU's `EnableAllSmuFeatures` start a link-speed retrain, which can drop the tunneled link on Intel `JHL9480` Thunderbolt 5 controllers. `macrdna-probe --allow-pcie-dpm` exists for experiments only.

## 4. Docks and enclosures

Any Thunderbolt enclosure that exposes the GPU's PCIe function through `TinyGPU.app` can work. Notes for desk docks built on the Intel `JHL9480` controller with an Analogix `ANX7415`/`ANX7406` USB-PD controller (for example the Negent Dockr):

- Connect the host to the dock's upstream port (on the Dockr, the bottom rear USB-C port closest to USB-A).
- **`ANX7415` boot-latch quirk:** powering the dock on with a Thunderbolt cable attached while no host completes USB-PD negotiation can wedge the controller. It then enumerates as a Billboard device (`1f29:7406`) without PCIe tunneling. Power the dock on with the dock-side Thunderbolt port empty, or unplug and replug the dock end of the cable. `macrdna doctor` flags this state.
- Check the dock or enclosure PSU rating against the GPU's board power before raising power caps.

## 5. The stock `TinyGPU.app` transport

macrdna uses the unmodified, Apple-signed, notarized `TinyGPU.app` PCIDriverKit extension (`org.tinygrad.tinygpu.driver2`, `TeamIdentifier=9YG3G8543N`). It matches PCI class `0x03000000` and registers the IOService `tinygpu`.

Install it with `macrdna setup` (guided) or `macrdna runtime install tinygpu` (pinned download, SHA-256 check, `codesign --verify --deep --strict`, `TeamIdentifier` check, install to `/Applications/TinyGPU.app` or `$MACRDNA_TINYGPU_APP`). Approve it under System Settings > General > Login Items & Extensions > Driver Extensions > TinyGPU if macOS asks, then run `macrdna doctor`.

Other processes cannot open the IOService directly (`kIOReturnNotPermitted`, `0xe00002e2`), because the entitlement belongs to `TinyGPU.app`'s own bundle. `macrdnad` instead launches `TinyGPU.app/Contents/MacOS/TinyGPU server <socket>` on a private `0700` socket and speaks its protocol: probe, BAR mapping, system-memory mapping by file descriptor, config read and write, reset, and MMIO.

### Primitives implemented in userspace

1. **No unmap for DMA memory.** DMA mappings live until the client disconnects, so `macrdnad` suballocates all coherent and GTT memory from a persistent, growable slab pool (`8 x 64 MiB` initially, up to `16 x 64 MiB`).
2. **No MSI-X.** `macrdnad` polls the GPU's interrupt ring (`50 us` by default) and injects the interrupt into `amdgpu`.

## 6. Operational safety

- **Never kill the `TinyGPU.app` DriverKit process.** Terminating a DriverKit extension that owns a live PCIe device can panic the kernel through `IOPCIFamily`. Stopping or restarting `macrdnad` is safe: `TinyGPU.app` stays up and releases client DMA records when the socket closes.
- **Power and OverDrive.** `macrdnad` enables SMU OverDrive by default so `macrdna power` can change the power cap, fan curve, and acoustic limits (`--no-overdrive` disables it). Raising the cap above the VBIOS default (`macrdna power set <W> --allow-over-default`) or lowering fan curves increases thermal and PSU load. Check enclosure headroom and watch junction and memory temperatures with `macrdna status` after any change. Settings persist in `~/.config/macrdna/power.json` (`$MACRDNA_POWER_CONFIG`).
- **Shared Macs.** By default the socket is `/tmp/macrdnad.sock` with mode `0600`, owned by the daemon's user, and every client's UID is checked. On a multi-user Mac, set `MACRDNA_SOCKET` to a path inside a private `0700` directory (for example `~/.cache/macrdna/macrdnad.sock`) so no other account can pre-create the default path.
