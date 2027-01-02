#!/usr/bin/env bash
# Offline verification of the isolated Mesa RADV build and its lazy Metal WSI hook.
set -euo pipefail

cd "$(dirname "$0")/.."
ROOT="$(pwd)"

RAD_LIB="$ROOT/build/radv/install/lib/libvulkan_radeon.dylib"
WSI_LIB="$ROOT/build/radv/install/lib/libmacrdna_wsi_metal.dylib"
MTL_LIB="$ROOT/build/radv/install/lib/libmacrdna_metal.dylib"

[[ -f "$RAD_LIB" ]] || { echo "FAIL: missing $RAD_LIB (run 'make radv' first)" >&2; exit 1; }
[[ -f "$WSI_LIB" ]] || { echo "FAIL: missing $WSI_LIB" >&2; exit 1; }
[[ -f "$MTL_LIB" ]] || { echo "FAIL: missing $MTL_LIB" >&2; exit 1; }

# Linked libraries of a Mach-O (thin or universal), one per line.
# otool -L indents every install-name / dylib line and leaves file/architecture
# header lines unindented, so filtering for leading whitespace drops headers
# across all slices.
macho_deps() {
  otool -L "$1" | grep -E '^[[:space:]]+' | sed -E 's/^[[:space:]]+//; s/ \(compatibility version .*$//'
}

# LC_RPATH entries of a Mach-O, one per line.
macho_rpaths() {
  otool -l "$1" | awk '
    /cmd LC_RPATH/ { f = 1; next }
    f && /^[[:space:]]*path / {
      sub(/^[[:space:]]*path /, "")
      sub(/ \(offset [0-9]+\)$/, "")
      print
      f = 0
    }'
}

# 1. Verify lazy dlopen: libvulkan_radeon.dylib must NOT directly link libmacrdna_wsi_metal.dylib
rad_deps="$(macho_deps "$RAD_LIB")"
if grep -q 'libmacrdna_wsi_metal' <<<"$rad_deps"; then
  echo "FAIL: libvulkan_radeon.dylib directly links libmacrdna_wsi_metal (must be lazy dlopen)" >&2
  exit 1
fi

# 1b. Verify macrdna_mirror core is statically linked in every slice of libvulkan_radeon.dylib
#     and patches 0004 and 0005 are present.
MIRROR_PATCH="$ROOT/patches/mesa/0004-radv-macrdna-vram-mirror-core.patch"
EDB_MIRROR_PATCH="$ROOT/patches/mesa/0005-radv-macrdna-edb-mirror.patch"
[[ -f "$MIRROR_PATCH" ]] || { echo "FAIL: missing $MIRROR_PATCH" >&2; exit 1; }
[[ -f "$EDB_MIRROR_PATCH" ]] || { echo "FAIL: missing $EDB_MIRROR_PATCH" >&2; exit 1; }
for slice_arch in $(lipo -archs "$RAD_LIB"); do
  rad_syms="$(nm -arch "$slice_arch" -U "$RAD_LIB")"
  for sym in _macrdna_mirror_bo_create _macrdna_mirror_bo_destroy \
             _macrdna_mirror_mark_dirty _macrdna_mirror_collect_writer_spans \
             _macrdna_mirror_scan_diff_spans; do
    grep -qE "[[:space:]]${sym}\$" <<<"$rad_syms" ||
      { echo "FAIL: missing symbol $sym ($slice_arch) in $RAD_LIB" >&2; exit 1; }
  done
done

# 2. Verify libmacrdna_wsi_metal.dylib exports required ABI symbols (exact names)
wsi_syms="$(nm -gU "$WSI_LIB" | awk '{print $NF}')"
for sym in _macrdna_wsi_metal_abi_version _macrdna_wsi_metal_query_layer_extent \
           _macrdna_wsi_metal_create _macrdna_wsi_metal_present _macrdna_wsi_metal_destroy; do
  grep -qxF "$sym" <<<"$wsi_syms" || { echo "FAIL: missing symbol $sym in $WSI_LIB" >&2; exit 1; }
done

# 3. Verify libmacrdna_wsi_metal.dylib has clean relocatable links: libmacrdna_metal.dylib
#    through @rpath, no non-system absolute paths, and no rpath that leaves its own directory.
wsi_deps="$(macho_deps "$WSI_LIB")"
grep -qxF '@rpath/libmacrdna_metal.dylib' <<<"$wsi_deps" ||
  { echo "FAIL: $WSI_LIB does not link @rpath/libmacrdna_metal.dylib" >&2; exit 1; }
wsi_abs_deps="$(grep -E '^/' <<<"$wsi_deps" | grep -vE '^/(usr/lib|System)/' || true)"
[[ -z "$wsi_abs_deps" ]] ||
  { echo "FAIL: $WSI_LIB links non-system absolute paths:" >&2; echo "$wsi_abs_deps" >&2; exit 1; }
wsi_bad_rpaths="$(macho_rpaths "$WSI_LIB" | grep -E '^/|\.\./' || true)"
[[ -z "$wsi_bad_rpaths" ]] ||
  { echo "FAIL: $WSI_LIB has rpaths outside its own directory:" >&2; echo "$wsi_bad_rpaths" >&2; exit 1; }

# 4. Verify macrdna patches never leak into third_party/mac_linuxgpu/third_party/mesa
if grep -q 'macrdna_wsi_metal' "$ROOT/third_party/mac_linuxgpu/third_party/mesa/src/vulkan/wsi/wsi_common_metal.c" 2>/dev/null; then
  echo "FAIL: macrdna WSI patch leaked into third_party/mac_linuxgpu/third_party/mesa" >&2
  exit 1
fi
mlg_dirty="$(git -C "$ROOT/third_party/mac_linuxgpu" status --porcelain --ignore-submodules=dirty --untracked-files=no || true)"
[[ -z "$mlg_dirty" ]] || { echo "FAIL: third_party/mac_linuxgpu tracked files modified:" >&2; echo "$mlg_dirty" >&2; exit 1; }

# 5. Verify --only-extra radv installs a complete @rpath set into an empty prefix:
#    every @rpath library a staged dylib loads must sit beside it.
STAGE_TMP="$(mktemp -d "${TMPDIR:-/tmp}/macrdna-radv-stage.XXXXXX")"
trap 'rm -rf "$STAGE_TMP"' EXIT
bash "$ROOT/scripts/install-prefix.sh" --only-extra radv --stage-existing --no-deps --no-symlink \
  --prefix "$STAGE_TMP/prefix" --bin-dir "$STAGE_TMP/bin" --version 0.0.0-test \
  >"$STAGE_TMP/install-prefix.log" 2>&1 || {
  echo "FAIL: install-prefix.sh --only-extra radv --stage-existing failed:" >&2
  cat "$STAGE_TMP/install-prefix.log" >&2
  exit 1
}
STAGED_LIB="$STAGE_TMP/prefix/lib"
for lib in libvulkan_radeon libmacrdna_wsi_metal libmacrdna_metal libdrm_mlg libmlg_drm; do
  [[ -f "$STAGED_LIB/$lib.dylib" ]] ||
    { echo "FAIL: --only-extra radv did not stage $lib.dylib" >&2; exit 1; }
  while IFS= read -r dep; do
    case "$dep" in
      @rpath/*)
        [[ -f "$STAGED_LIB/${dep#@rpath/}" ]] ||
          { echo "FAIL: staged $lib.dylib loads $dep, which the prefix lacks" >&2; exit 1; }
        ;;
    esac
  done < <(macho_deps "$STAGED_LIB/$lib.dylib")
done
echo "PASS: test_radv_wsi_metal_offline"
