# Gaming Recipe (DXVK + vkd3d-proton over Mesa RADV)

Opt-in recipe that stages pinned **DXVK** (Direct3D 8/9/10/11 → Vulkan) and **vkd3d-proton** (Direct3D 12 → Vulkan) release DLLs under `<prefix>/apps/gaming/` and launches Windows games via CrossOver / Wine (both Rosetta 2 `x86_64` bottles and native `arm64` WoW64 builds) against `macrdna`'s universal `arm64 + x86_64` Mesa RADV ICD.

## Prerequisites

1. Build and install the universal RADV runtime (`make radv-universal && ./install.sh` or `macrdna runtime install radv`).
2. Start `macrdnad` with the gaming DART preset:
   ```sh
   macrdna daemon --gaming            # Mac-screen Metal WSI (Milestone 2)
   macrdna daemon --gaming --display  # External R9700 monitor scanout (Milestone 1)
   ```
3. Install CrossOver or Wine (`brew install --cask wine-stable` or CrossOver.app).

## Install & Run

```sh
macrdna app install gaming
macrdna app run gaming -- --bottle ~/Games/prefix -- game.exe
macrdna app run gaming -- --output auto --mode fullscreen --bottle ~/Games/prefix -- game.exe
```
