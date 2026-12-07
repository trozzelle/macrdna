# ADR 0002: AMD-Safe Multi-Device Selection Before Reset

Status: accepted

## Context

`macrdnad` talks to attached Thunderbolt PCIe GPUs through the stock, unmodified Apple-signed `TinyGPU.app` DriverKit host (`org.tinygrad.tinygpu.driver2`). A host Mac may have multiple Thunderbolt PCIe devices attached simultaneously — including non-AMD GPUs (for example NVIDIA cards) or non-display AMD PCI functions (such as HDMI audio devices, PCI class `0x0403`).

Issuing `CMD_RESET` or `CMD_MAP_BAR` before identifying the target device would reset an unrelated GPU or audio function on the bus. At the same time, stock single-device `TinyGPU.app` builds return unsupported (`status = 1`, `resp0 = 0`) for `CMD_PROBE` and only serve `dev_id = 0`.

## Decision

1. **Read-only discovery first (`src/tinygpu_select.{h,c}`):** Before issuing `CMD_RESET`, `CMD_MAP_BAR`, or any `CMD_CFG_WRITE`, `macrdna_tinygpu_select_amd()` probes the `TinyGPU` server using strictly read-only operations (`CMD_PROBE` and `CMD_CFG_READ`).
2. **AMD display/compute filter:** Only devices matching PCI vendor `0x1002` (`MACRDNA_PCI_VENDOR_AMD`) and PCI base class `0x03` (display/compute controller) are eligible. Non-AMD devices and non-`0x03` functions (such as `0x0403` audio) are never selected, reset, or mapped.
3. **Explicit selector grammar (`--device` / `$MACRDNA_DEVICE`):**
   - `auto` (default): selects the first eligible AMD display/compute GPU.
   - `index:<N>`: inspects `dev_id = N` (`0 <= N < 16`) and rejects it with `-ENODEV` unless it is an eligible AMD display/compute GPU.
   - `pci:1002:<XXXX>`: selects the first eligible AMD display/compute GPU matching device ID `0xXXXX`; non-`1002` vendor specs are rejected at parse time with `-EINVAL`.
4. **Stock single-device compatibility:** When `CMD_PROBE` returns `status != 0` with `resp0 == 0` (stock single-device `TinyGPU.app`), the selector falls back to read-only `CMD_CFG_READ` inspection of `dev_id = 0` and still enforces the AMD vendor + class `0x03` check before any reset.

## Consequences

- `macrdnad` and `macrdna-probe` never reset or map non-AMD GPUs or auxiliary PCI functions even in multi-device Thunderbolt setups.
- `src/tinygpu_select.{h,c}` carries zero `mac_linuxgpu` dependencies and is verified offline over `AF_UNIX` `socketpair()` in `tests/test_tinygpu_bridge_select.c`.
- `macrdna_tinygpu_select_amd()` logs all probed `TinyGPU` PCI devices (vendor, device ID, revision, class) without issuing `CMD_RESET` when no matching AMD GPU is found, and `macrdna doctor` inspects attached AMD `IOPCIDevice` entries via read-only `ioreg` without opening or resetting `TinyGPU`.
