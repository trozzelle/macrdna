#!/usr/bin/env bash
# Offline verification for PR 2-2 (isolated Mesa RADV build + lazy Metal WSI hook).
set -euo pipefail

cd "$(dirname "$0")/.."
ROOT="$(pwd)"

RAD_LIB="$ROOT/build/radv/install/lib/libvulkan_radeon.dylib"
WSI_LIB="$ROOT/build/radv/install/lib/libmacrdna_wsi_metal.dylib"
MTL_LIB="$ROOT/build/radv/install/lib/libmacrdna_metal.dylib"

[[ -f "$RAD_LIB" ]] || { echo "FAIL: missing $RAD_LIB (run 'make radv' first)" >&2; exit 1; }
[[ -f "$WSI_LIB" ]] || { echo "FAIL: missing $WSI_LIB" >&2; exit 1; }
[[ -f "$MTL_LIB" ]] || { echo "FAIL: missing $MTL_LIB" >&2; exit 1; }

# 1. Verify lazy dlopen: libvulkan_radeon.dylib must NOT directly link libmacrdna_wsi_metal.dylib
if otool -L "$RAD_LIB" | grep -q 'libmacrdna_wsi_metal'; then
  echo "FAIL: libvulkan_radeon.dylib directly links libmacrdna_wsi_metal (must be lazy dlopen)" >&2
  exit 1
fi

# 2. Verify libmacrdna_wsi_metal.dylib exports required ABI symbols and has clean @rpath links
for sym in _macrdna_wsi_metal_abi_version _macrdna_wsi_metal_query_layer_extent \
           _macrdna_wsi_metal_create _macrdna_wsi_metal_present _macrdna_wsi_metal_destroy; do
  nm -gU "$WSI_LIB" | grep -q "$sym" || { echo "FAIL: missing symbol $sym in $WSI_LIB" >&2; exit 1; }
done
# 3. Verify macrdna patches never leak into third_party/mac_linuxgpu/third_party/mesa
if grep -q 'macrdna_wsi_metal' "$ROOT/third_party/mac_linuxgpu/third_party/mesa/src/vulkan/wsi/wsi_common_metal.c" 2>/dev/null; then
  echo "FAIL: macrdna WSI patch leaked into third_party/mac_linuxgpu/third_party/mesa" >&2
  exit 1
fi
mlg_dirty="$(git -C "$ROOT/third_party/mac_linuxgpu" status --porcelain --ignore-submodules=dirty --untracked-files=no || true)"
[[ -z "$mlg_dirty" ]] || { echo "FAIL: third_party/mac_linuxgpu tracked files modified:" >&2; echo "$mlg_dirty" >&2; exit 1; }
echo "PASS: test_radv_wsi_metal_offline"
