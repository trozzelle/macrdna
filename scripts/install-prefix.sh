#!/usr/bin/env bash
#
# scripts/install-prefix.sh — stage macrdna into a relocatable SDK prefix or
# release archive, generate relocatable pkg-config + macrdnaConfig.cmake files,
# and verify every Mach-O load path with otool -L.

set -euo pipefail
export PATH="$PATH:${HOMEBREW_PREFIX:+$HOMEBREW_PREFIX/bin:}/opt/homebrew/bin:/usr/local/bin"

MACOS_MIN_VERSION="${MACOS_MIN_VERSION:-${MACOSX_DEPLOYMENT_TARGET:-15.0}}"
export MACOS_MIN_VERSION
export MACOSX_DEPLOYMENT_TARGET="$MACOS_MIN_VERSION"

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

PREFIX="${MACRDNA_HOME:-$HOME/.local/macrdna}"
BIN_DIR="$HOME/.local/bin"
CREATE_SYMLINK=1
EXTRA_CSV=""
ONLY_EXTRA_CSV=""
WITH_HIP=1
WITH_RADV=1
WITH_HSA=1
STAGE_EXISTING=0
DIST_DIR=""
VERSION=""

usage() {
  cat <<EOF
Usage: $0 [options]

Options:
  --prefix PATH       Installation prefix (default: \$MACRDNA_HOME or ~/.local/macrdna)
  --bin-dir PATH      Directory for 'macrdna' symlink (default: ~/.local/bin)
  --no-symlink        Do not create <bin-dir>/macrdna symlink
  --extra CSV         Extra optional runtimes to build & stage (hip,radv,hsa,firmware-all)
  --only-extra CSV    Build & stage only the specified optional runtimes into prefix
  --no-hip            Skip building/staging the native HIP 7 runtime
  --no-radv           Skip building/staging the Mesa RADV Vulkan ICD
  --no-hsa            Skip building/staging the native HSA runtime
  --no-deps           Do not auto-install missing Homebrew dependencies
  --stage-existing    Stage already-built artifacts from build/ without rebuilding
  --dist-dir DIR      Produce clean release archive in DIR (omits source_root)
  --version VER       Override version string (default: git describe or 0.1.0-dev)
  -h, --help          Show this help
EOF
}

step() { printf '\n==> %s\n' "$*"; }
die()  { printf 'install-prefix: error: %s\n' "$*" >&2; exit 1; }
require_arg() { [[ "$2" -ge 2 ]] || die "$1 requires a value"; }

is_known_extra() {
  case "$1" in
    hip|radv|hsa|firmware-all) return 0 ;;
    *) return 1 ;;
  esac
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --prefix)         require_arg "$1" $#; PREFIX="$2"; shift 2 ;;
    --bin-dir)        require_arg "$1" $#; BIN_DIR="$2"; shift 2 ;;
    --no-symlink)     CREATE_SYMLINK=0; shift ;;
    --extra)          require_arg "$1" $#; EXTRA_CSV="$2"; shift 2 ;;
    --only-extra)     require_arg "$1" $#; ONLY_EXTRA_CSV="$2"; shift 2 ;;
    --no-hip)         WITH_HIP=0; shift ;;
    --no-radv)        WITH_RADV=0; shift ;;
    --no-hsa)         WITH_HSA=0; shift ;;
    --no-deps)        shift ;; # accepted for caller compatibility; this script never installs Homebrew deps
    --stage-existing) STAGE_EXISTING=1; shift ;;
    --dist-dir)       require_arg "$1" $#; DIST_DIR="$2"; shift 2 ;;
    --version)        require_arg "$1" $#; VERSION="$2"; shift 2 ;;
    -h|--help)        usage; exit 0 ;;
    *)                die "unknown option: $1" ;;
  esac
done

if [[ -n "$EXTRA_CSV" && -n "$ONLY_EXTRA_CSV" ]]; then
  die "--extra and --only-extra cannot be combined"
fi

case "$PREFIX" in /*) ;; *) PREFIX="$PWD/$PREFIX" ;; esac
PREFIX="${PREFIX%/}"
case "$BIN_DIR" in /*) ;; *) BIN_DIR="$PWD/$BIN_DIR" ;; esac
BIN_DIR="${BIN_DIR%/}"

if [[ -z "$VERSION" ]]; then
  VERSION="$(git -C "$ROOT" describe --tags --always 2>/dev/null | sed -E 's/^v([0-9])/\1/' || echo "0.1.0-dev")"
fi
if [[ ! "$VERSION" =~ ^[A-Za-z0-9._+-]+$ ]]; then
  die "invalid --version '$VERSION' (allowed characters: A-Za-z0-9._+-)"
fi
SELECTED_EXTRAS=()
add_extra_unique() {
  local item="$1"
  [[ -n "$item" ]] || return 0
  is_known_extra "$item" || die "unknown optional runtime: '$item' (expected hip,radv,hsa,firmware-all)"
  local cur
  for cur in "${SELECTED_EXTRAS[@]+"${SELECTED_EXTRAS[@]}"}"; do
    [[ "$cur" == "$item" ]] && return 0
  done
  SELECTED_EXTRAS+=("$item")
}

parse_csv_extras() {
  local csv="$1"
  local IFS=','
  local raw trimmed
  for raw in $csv; do
    trimmed="${raw#"${raw%%[![:space:]]*}"}"
    trimmed="${trimmed%"${trimmed##*[![:space:]]}"}"
    [[ -n "$trimmed" ]] && add_extra_unique "$trimmed"
  done
}

STAGE_CORE=1
if [[ -n "$ONLY_EXTRA_CSV" ]]; then
  STAGE_CORE=0
  WITH_HIP=0
  WITH_RADV=0
  WITH_HSA=0
  CREATE_SYMLINK=0
  parse_csv_extras "$ONLY_EXTRA_CSV"
  [[ ${#SELECTED_EXTRAS[@]} -gt 0 ]] || die "--only-extra requires at least one runtime name"
else
  (( WITH_HIP ))  && add_extra_unique "hip"
  (( WITH_RADV )) && add_extra_unique "radv"
  (( WITH_HSA ))  && add_extra_unique "hsa"
  [[ -n "$EXTRA_CSV" ]] && parse_csv_extras "$EXTRA_CSV"
fi

has_extra() {
  local target="$1" cur
  for cur in "${SELECTED_EXTRAS[@]+"${SELECTED_EXTRAS[@]}"}"; do
    [[ "$cur" == "$target" ]] && return 0
  done
  return 1
}

DIST_TMP=""
TRACK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/macrdna-track.XXXXXX")"
cleanup() {
  rm -rf "$TRACK_DIR"
  [[ -z "$DIST_TMP" || ! -d "$DIST_TMP" ]] || rm -rf "$DIST_TMP"
}
trap cleanup EXIT

IS_DIST=0
if [[ -n "$DIST_DIR" ]]; then
  IS_DIST=1
  CREATE_SYMLINK=0
  DIST_TMP="$(mktemp -d "${TMPDIR:-/tmp}/macrdna-dist.XXXXXX")"
  PREFIX="$DIST_TMP/macrdna-${VERSION}-macos-arm64"
fi

# Phase 1: Build requested components unless --stage-existing
if (( STAGE_EXISTING == 0 )); then
  bash "$ROOT/scripts/fetch-mac-linuxgpu.sh"
  NCPU="$(sysctl -n hw.ncpu 2>/dev/null || echo 8)"
  if (( STAGE_CORE )); then
    step "Building core macrdna daemon, libraries, and CLI"
    core_targets=(macrdnad macrdna-probe macrdna-stat libdrm-mlg metal)
    if [[ -f "$ROOT/src/cli/macrdna_main.cpp" ]]; then
      core_targets+=(macrdna)
    fi
    make -C "$ROOT" -j "$NCPU" MACRDNA_VERSION="$VERSION" "${core_targets[@]}"
    make -C "$ROOT" firmware
  fi
  if has_extra "hip"; then
    step "Building native macOS HIP 7 runtime + ROCm 7.0 sysroot"
    make -C "$ROOT" hip
  fi
  if has_extra "radv"; then
    step "Building Mesa 26.2.4 RADV Vulkan ICD"
    make -C "$ROOT" radv
  fi
  if has_extra "hsa"; then
    step "Building native HSA runtime"
    make -C "$ROOT" -j "$NCPU" hsa
  fi
  if has_extra "firmware-all"; then
    step "Fetching full pinned RDNA 3/4 amdgpu firmware set"
    bash "$ROOT/scripts/fetch-firmware.sh" --all --out "$ROOT/build/firmware"
  fi
fi

# Phase 2: Stage into relocatable <prefix>
mkdir -p \
  "$PREFIX/bin" \
  "$PREFIX/libexec/macrdna" \
  "$PREFIX/lib/pkgconfig" \
  "$PREFIX/lib/cmake/macrdna" \
  "$PREFIX/include/macrdna" \
  "$PREFIX/share/macrdna/licenses" \
  "$PREFIX/share/macrdna/patches" \
  "$PREFIX/share/vulkan/icd.d"

record_file() { printf '%s\n' "$2" >> "$TRACK_DIR/${1}.files"; }

stage_exec() {
  local rt="$1" src="$2" rel="$3"
  local dst="$PREFIX/$rel"
  mkdir -p "$(dirname "$dst")"
  install -m 755 "$src" "$dst"
  record_file "$rt" "$rel"
}

stage_file() {
  local rt="$1" src="$2" rel="$3"
  local dst="$PREFIX/$rel"
  mkdir -p "$(dirname "$dst")"
  install -m 644 "$src" "$dst"
  record_file "$rt" "$rel"
}

macho_rpaths() {
  otool -l "$1" | awk '
    /cmd LC_RPATH/ { f = 1; next }
    f && /^[[:space:]]*path / {
      sub(/^[[:space:]]*path /, "")
      sub(/ \(offset [0-9]+\)$/, "")
      if (!seen[$0]++) print
      f = 0
    }'
}

macho_deps() {
  local target="$1" kind="${2:-exe}" skip_id=0
  [[ "$kind" == "dylib" ]] && skip_id=1
  otool -L "$target" | awk -v skip_id="$skip_id" '
    /^[^[:space:]]/ { slice_line = 0; next }
    {
      slice_line++
      if (skip_id && slice_line == 1) next
      sub(/^[[:space:]]+/, "")
      sub(/ \(compatibility version .*$/, "")
      if (length($0) > 0 && !seen[$0]++) print
    }'
}

relocate_macho() {
  local target="$1" kind="$2" rel_rpath="$3"
  chmod u+w "$target"
  if [[ "$kind" == "dylib" ]]; then
    install_name_tool -id "@rpath/$(basename "$target")" "$target"
  fi
  local rp
  while IFS= read -r rp; do
    [[ -n "$rp" ]] || continue
    case "$rp" in
      @loader_path*|@executable_path*) ;;
      *) install_name_tool -delete_rpath "$rp" "$target" 2>/dev/null || true ;;
    esac
  done < <(macho_rpaths "$target")
  if ! macho_rpaths "$target" | grep -qxF "$rel_rpath"; then
    install_name_tool -add_rpath "$rel_rpath" "$target" 2>/dev/null || true
  fi
  local dep base
  while IFS= read -r dep; do
    [[ -n "$dep" ]] || continue
    case "$dep" in
      /System/*|/usr/lib/*|@rpath/*|@loader_path/*|@executable_path/*) ;;
      *)
        base="$(basename "$dep")"
        if [[ -e "$PREFIX/lib/$base" ]]; then
          install_name_tool -change "$dep" "@rpath/$base" "$target"
        fi
        ;;
    esac
  done < <(macho_deps "$target" "$kind")
  codesign --force --sign - "$target" 2>/dev/null || true
}

verify_macho_relocation() {
  local target="$1" kind="$2"
  local bad=0 dep rp
  while IFS= read -r dep; do
    [[ -n "$dep" ]] || continue
    case "$dep" in
      /System/*|/usr/lib/*|@rpath/*|@loader_path/*|@executable_path/*) ;;
      /opt/homebrew/*|/usr/local/*)
        # Allowed only for external system/Homebrew libraries not staged inside prefix
        local base
        base="$(basename "$dep")"
        if [[ -e "$PREFIX/lib/$base" ]]; then
          echo "install-prefix: non-relocated dep in $target: $dep" >&2
          bad=1
        fi
        ;;
      *)
        echo "install-prefix: disallowed absolute dep in $target: $dep" >&2
        bad=1
        ;;
    esac
  done < <(macho_deps "$target" "$kind")
  while IFS= read -r rp; do
    [[ -n "$rp" ]] || continue
    case "$rp" in
      @loader_path*|@executable_path*) ;;
      *)
        echo "install-prefix: non-relocatable LC_RPATH in $target: $rp" >&2
        bad=1
        ;;
    esac
  done < <(macho_rpaths "$target")
  return "$bad"
}

if (( STAGE_CORE )); then
  step "Staging core binaries, dylibs, and public SDK headers"
  [[ -x "$ROOT/build/macrdnad" ]] && stage_exec core "$ROOT/build/macrdnad" "libexec/macrdna/macrdnad"
  [[ -x "$ROOT/build/macrdna-probe" ]] && stage_exec core "$ROOT/build/macrdna-probe" "libexec/macrdna/macrdna-probe"
  [[ -x "$ROOT/build/macrdna-stat" ]] && stage_exec core "$ROOT/build/macrdna-stat" "bin/macrdna-stat"
  [[ -x "$ROOT/build/macrdna" ]] && stage_exec core "$ROOT/build/macrdna" "bin/macrdna"
  [[ -x "$ROOT/scripts/macrdna-hipcc.sh" ]] && stage_exec core "$ROOT/scripts/macrdna-hipcc.sh" "bin/macrdna-hipcc"

  [[ -f "$ROOT/build/metal/libmacrdna_metal.dylib" ]] && stage_exec core "$ROOT/build/metal/libmacrdna_metal.dylib" "lib/libmacrdna_metal.dylib"
  [[ -f "$ROOT/build/libdrm-mlg/lib/libmlg_drm.dylib" ]] && stage_exec core "$ROOT/build/libdrm-mlg/lib/libmlg_drm.dylib" "lib/libmlg_drm.dylib"
  [[ -f "$ROOT/build/libdrm-mlg/lib/libdrm_mlg.dylib" ]] && stage_exec core "$ROOT/build/libdrm-mlg/lib/libdrm_mlg.dylib" "lib/libdrm_mlg.dylib"

  # Public macrdna headers (include/macrdna/* + direct quoted includes)
  stage_file core "$ROOT/src/macrdna_wire.h"       "include/macrdna/wire.h"
  stage_file core "$ROOT/src/macrdna_metal.h"      "include/macrdna/metal.h"
  stage_file core "$ROOT/src/macrdna_metal_ring.h" "include/macrdna/metal_ring.h"
  stage_file core "$ROOT/src/macrdna_metal_hip.h"  "include/macrdna/metal_hip.h"
  stage_file core "$ROOT/src/macrdna_metal_hsa.h"  "include/macrdna/metal_hsa.h"
  stage_file core "$ROOT/src/macrdna_mlg_ext.h"    "include/macrdna/mlg_ext.h"
  stage_file core "$ROOT/src/macrdna_discover.h"   "include/macrdna/discover.h"
  # Zero-dependency Python discovery helper
  stage_file core "$ROOT/scripts/macrdna_discover.py" "share/macrdna/python/macrdna_discover.py"
  # Compatibility header names referenced internally by metal.h / metal_hip.h / metal_hsa.h
  stage_file core "$ROOT/src/macrdna_metal.h"      "include/macrdna/macrdna_metal.h"
  stage_file core "$ROOT/src/macrdna_metal_ring.h" "include/macrdna/macrdna_metal_ring.h"

  # libdrm / sanitized Linux UAPI headers (for Vulkan/libamdf/downstream DRM consumers)
  if [[ -d "$ROOT/build/libdrm-mlg/include" ]]; then
    mkdir -p "$PREFIX/include/libdrm" "$PREFIX/include/macrdna-uapi" "$PREFIX/include/rt"
    cp -R "$ROOT/build/libdrm-mlg/include/"* "$PREFIX/include/"
  fi

  # Licenses & patches
  [[ -f "$ROOT/LICENSE" ]] && stage_file core "$ROOT/LICENSE" "share/macrdna/licenses/LICENSE"
  [[ -f "$ROOT/THIRD_PARTY_LICENSES.md" ]] && stage_file core "$ROOT/THIRD_PARTY_LICENSES.md" "share/macrdna/licenses/THIRD_PARTY_LICENSES.md"
  if [[ -d "$ROOT/LICENSES" ]]; then
    for lf in "$ROOT/LICENSES"/*; do
      [[ -f "$lf" ]] && stage_file core "$lf" "share/macrdna/licenses/$(basename "$lf")"
    done
  fi
  if [[ -f "$ROOT/patches/hrx-system/macrdna-macos-arm64.patch" ]]; then
    stage_file core "$ROOT/patches/hrx-system/macrdna-macos-arm64.patch" "share/macrdna/patches/hrx-system/macrdna-macos-arm64.patch"
  fi

  # Firmware (prefer build/firmware/amdgpu, fallback to third_party/mac_linuxgpu/build/firmware/amdgpu)
  FW_SRC=""
  if [[ -d "$ROOT/build/firmware/amdgpu" ]]; then
    FW_SRC="$ROOT/build/firmware/amdgpu"
  elif [[ -d "$ROOT/third_party/mac_linuxgpu/build/firmware/amdgpu" ]]; then
    FW_SRC="$ROOT/third_party/mac_linuxgpu/build/firmware/amdgpu"
  fi
  if [[ -n "$FW_SRC" ]]; then
    mkdir -p "$PREFIX/share/macrdna/firmware/amdgpu"
    cp -R "$FW_SRC/"* "$PREFIX/share/macrdna/firmware/amdgpu/"
  fi

  # Stage opt-in recipe scripts (never built by core; strictly isolated)
  if [[ -d "$ROOT/recipes" ]]; then
    mkdir -p "$PREFIX/libexec/macrdna/recipes"
    cp -R "$ROOT/recipes/"* "$PREFIX/libexec/macrdna/recipes/"
  fi
fi

# Optional runtime staging
if has_extra "hip"; then
  if [[ -e "$ROOT/build/hip/libamdhip64.dylib" ]]; then
    step "Staging native HIP 7 runtime"
    stage_exec hip "$ROOT/build/hip/libamdhip64.dylib" "lib/libamdhip64.dylib"
    ln -sf "libamdhip64.dylib" "$PREFIX/lib/libamdhip64.7.dylib"
    record_file hip "lib/libamdhip64.7.dylib"
    [[ -x "$ROOT/build/hip/hrx-info" ]] && stage_exec hip "$ROOT/build/hip/hrx-info" "libexec/macrdna/hrx-info"
  fi
  if [[ -d "$ROOT/build/rocm-sysroot/opt/rocm-7.0.0" ]]; then
    rm -rf "$PREFIX/share/macrdna/rocm-sysroot"
    mkdir -p "$PREFIX/share/macrdna/rocm-sysroot/opt"
    cp -R "$ROOT/build/rocm-sysroot/opt/rocm-7.0.0" "$PREFIX/share/macrdna/rocm-sysroot/opt/"
    mkdir -p "$PREFIX/share/macrdna/rocm-sysroot/opt/rocm-7.0.0/bin" \
             "$PREFIX/share/macrdna/rocm-sysroot/opt/rocm-7.0.0/lib"
    ln -sf "../../../../../../bin/macrdna-hipcc" "$PREFIX/share/macrdna/rocm-sysroot/opt/rocm-7.0.0/bin/hipcc"
    ln -sf "../../../../../../lib/libamdhip64.dylib" "$PREFIX/share/macrdna/rocm-sysroot/opt/rocm-7.0.0/lib/libamdhip64.dylib"
    ln -sf "../../../../../../lib/libamdhip64.7.dylib" "$PREFIX/share/macrdna/rocm-sysroot/opt/rocm-7.0.0/lib/libamdhip64.7.dylib"
    if [[ -e "$PREFIX/lib/libhsa-runtime64.dylib" ]]; then
      ln -sf "../../../../../../lib/libhsa-runtime64.dylib" "$PREFIX/share/macrdna/rocm-sysroot/opt/rocm-7.0.0/lib/libhsa-runtime64.dylib"
      ln -sf "../../../../../../lib/libhsa-runtime64.1.dylib" "$PREFIX/share/macrdna/rocm-sysroot/opt/rocm-7.0.0/lib/libhsa-runtime64.1.dylib"
    fi
    record_file hip "share/macrdna/rocm-sysroot"
  fi
fi

if has_extra "radv"; then
  if [[ -e "$ROOT/build/radv/install/lib/libvulkan_radeon.dylib" ]]; then
    step "Staging Mesa RADV Vulkan ICD"
    stage_exec radv "$ROOT/build/radv/install/lib/libvulkan_radeon.dylib" "lib/libvulkan_radeon.dylib"
    radv_api="1.4.335"
    if [[ -f "$ROOT/build/radv/install/share/vulkan/icd.d/radeon_icd.json" ]]; then
      parsed_api="$(sed -n 's/.*"api_version"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' "$ROOT/build/radv/install/share/vulkan/icd.d/radeon_icd.json" | head -n 1)"
      [[ -n "$parsed_api" ]] && radv_api="$parsed_api"
    fi
    cat > "$PREFIX/share/vulkan/icd.d/radeon_icd.json" <<JSON
{
    "ICD": {
        "api_version": "${radv_api}",
        "library_path": "../../../lib/libvulkan_radeon.dylib"
    },
    "file_format_version": "1.0.0"
}
JSON
    record_file radv "share/vulkan/icd.d/radeon_icd.json"
  fi
fi

if has_extra "hsa"; then
  if [[ -e "$ROOT/build/hsa/libhsa-runtime64.0.1.0.dylib" ]]; then
    step "Staging native HSA runtime"
    stage_exec hsa "$ROOT/build/hsa/libhsa-runtime64.0.1.0.dylib" "lib/libhsa-runtime64.0.1.0.dylib"
    ln -sf "libhsa-runtime64.0.1.0.dylib" "$PREFIX/lib/libhsa-runtime64.1.dylib"
    ln -sf "libhsa-runtime64.1.dylib" "$PREFIX/lib/libhsa-runtime64.dylib"
    record_file hsa "lib/libhsa-runtime64.1.dylib"
    record_file hsa "lib/libhsa-runtime64.dylib"
    if [[ -d "$PREFIX/share/macrdna/rocm-sysroot/opt/rocm-7.0.0" ]]; then
      mkdir -p "$PREFIX/share/macrdna/rocm-sysroot/opt/rocm-7.0.0/lib"
      ln -sf "../../../../../../lib/libhsa-runtime64.dylib" "$PREFIX/share/macrdna/rocm-sysroot/opt/rocm-7.0.0/lib/libhsa-runtime64.dylib"
      ln -sf "../../../../../../lib/libhsa-runtime64.1.dylib" "$PREFIX/share/macrdna/rocm-sysroot/opt/rocm-7.0.0/lib/libhsa-runtime64.1.dylib"
      record_file hsa "share/macrdna/rocm-sysroot/opt/rocm-7.0.0/lib/libhsa-runtime64.dylib"
      record_file hsa "share/macrdna/rocm-sysroot/opt/rocm-7.0.0/lib/libhsa-runtime64.1.dylib"
    fi
  fi
fi

if has_extra "firmware-all" && [[ -d "$ROOT/build/firmware/amdgpu" ]]; then
  mkdir -p "$PREFIX/share/macrdna/firmware/amdgpu"
  cp -R "$ROOT/build/firmware/amdgpu/"* "$PREFIX/share/macrdna/firmware/amdgpu/"
fi

# Generate relocatable pkg-config files (${pcfiledir}/../..)
step "Generating relocatable pkg-config and CMake package metadata"
if [[ -f "$PREFIX/lib/libmacrdna_metal.dylib" ]]; then
  cat > "$PREFIX/lib/pkgconfig/macrdna-metal.pc" <<EOF
prefix=\${pcfiledir}/../..
libdir=\${prefix}/lib
includedir=\${prefix}/include

Name: macrdna-metal
Description: Zero-copy Apple Silicon Metal <-> AMD RDNA DART slab fabric
Version: ${VERSION}
Libs: -L\${libdir} -Wl,-rpath,\${libdir} -lmacrdna_metal -framework Metal -framework Foundation
Cflags: -I\${includedir} -I\${includedir}/macrdna
EOF
fi

if [[ -f "$PREFIX/lib/libdrm_mlg.dylib" ]]; then
  cat > "$PREFIX/lib/pkgconfig/macrdna-drm.pc" <<EOF
prefix=\${pcfiledir}/../..
libdir=\${prefix}/lib
includedir=\${prefix}/include

Name: macrdna-drm
Description: Userspace AMD DRM/KFD client transport over macrdnad
Version: ${VERSION}
Libs: -L\${libdir} -Wl,-rpath,\${libdir} -ldrm_mlg -lmlg_drm
Cflags: -I\${includedir} -I\${includedir}/libdrm -I\${includedir}/macrdna
EOF
fi

if [[ -f "$PREFIX/lib/libamdhip64.dylib" ]]; then
  cat > "$PREFIX/lib/pkgconfig/macrdna-hip.pc" <<EOF
prefix=\${pcfiledir}/../..
libdir=\${prefix}/lib
includedir=\${prefix}/include
rocm_inc=\${prefix}/share/macrdna/rocm-sysroot/opt/rocm-7.0.0/include

Name: macrdna-hip
Description: Native macOS arm64 HIP 7 runtime over macrdnad
Version: ${VERSION}
Libs: -L\${libdir} -Wl,-rpath,\${libdir} -lamdhip64
Cflags: -I\${includedir} -I\${includedir}/macrdna -I\${rocm_inc}
EOF
fi

if [[ -f "$PREFIX/lib/libhsa-runtime64.dylib" ]]; then
  cat > "$PREFIX/lib/pkgconfig/macrdna-hsa.pc" <<EOF
prefix=\${pcfiledir}/../..
libdir=\${prefix}/lib
includedir=\${prefix}/include

Name: macrdna-hsa
Description: Native macOS arm64 HSA runtime over macrdnad
Version: ${VERSION}
Libs: -L\${libdir} -Wl,-rpath,\${libdir} -lhsa-runtime64
Cflags: -I\${includedir} -I\${includedir}/macrdna
EOF
fi

sed "s|@MACRDNA_VERSION@|${VERSION}|g" \
  "$ROOT/packaging/cmake/macrdnaConfig.cmake.in" \
  > "$PREFIX/lib/cmake/macrdna/macrdnaConfig.cmake"

# Relocate Mach-O binaries & dylibs and verify with otool -L
step "Relocating and verifying Mach-O load paths"
for dylib in "$PREFIX/lib/"*.dylib; do
  [[ -f "$dylib" && ! -L "$dylib" ]] || continue
  relocate_macho "$dylib" dylib "@loader_path"
  verify_macho_relocation "$dylib" dylib || die "Mach-O verification failed for $dylib"
done
for exe in "$PREFIX/bin/"* "$PREFIX/libexec/macrdna/"*; do
  [[ -f "$exe" && ! -L "$exe" ]] || continue
  file "$exe" | grep -q "Mach-O" || continue
  if [[ "$exe" == "$PREFIX/bin/"* ]]; then
    relocate_macho "$exe" exe "@executable_path/../lib"
  else
    relocate_macho "$exe" exe "@executable_path/../../lib"
  fi
  verify_macho_relocation "$exe" exe || die "Mach-O verification failed for $exe"
done

# Write VERSION and merge install.json manifest (object-per-runtime schema)
printf '%s\n' "$VERSION" > "$PREFIX/share/macrdna/VERSION"
python3 - "$PREFIX/share/macrdna/install.json" "$VERSION" "$IS_DIST" "$ROOT" "$PREFIX" "$TRACK_DIR" "$STAGE_CORE" <<'PY'
import datetime, json, pathlib, sys
manifest_path, version, is_dist, root, prefix, track_dir, stage_core = sys.argv[1:8]
mp = pathlib.Path(manifest_path)
td = pathlib.Path(track_dir)

doc = {}
if mp.exists() and stage_core == "0":
    try:
        loaded = json.loads(mp.read_text())
        if isinstance(loaded, dict):
            doc = loaded
    except Exception:
        doc = {}

runtimes = doc.get("runtimes")
if not isinstance(runtimes, dict):
    runtimes = {}
runtimes = {k: v for k, v in runtimes.items() if isinstance(v, dict)}

for f in sorted(td.glob("*.files")):
    rt = f.stem
    files = []
    seen = set()
    for line in f.read_text().splitlines():
        line = line.strip()
        if line and line not in seen:
            seen.add(line)
            files.append(line)
    if rt == "hip" and (pathlib.Path(prefix) / "lib/pkgconfig/macrdna-hip.pc").exists():
        files.append("lib/pkgconfig/macrdna-hip.pc")
    elif rt == "hsa" and (pathlib.Path(prefix) / "lib/pkgconfig/macrdna-hsa.pc").exists():
        files.append("lib/pkgconfig/macrdna-hsa.pc")
    if files:
        runtimes[rt] = {"version": version, "files": files}

doc["version"] = version
doc["installed_at"] = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
doc["runtimes"] = runtimes
if is_dist == "0":
    if stage_core == "1" or "source_root" not in doc:
        doc["source_root"] = root
else:
    doc.pop("source_root", None)
mp.write_text(json.dumps(doc, indent=2) + "\n")
PY
if (( CREATE_SYMLINK )) && [[ -x "$PREFIX/bin/macrdna" ]]; then
  mkdir -p "$BIN_DIR"
  ln -sf "$PREFIX/bin/macrdna" "$BIN_DIR/macrdna"
fi

if (( IS_DIST )); then
  mkdir -p "$DIST_DIR"
  ARCHIVE="$DIST_DIR/macrdna-${VERSION}-macos-arm64.tar.gz"
  COPYFILE_DISABLE=1 tar -czf "$ARCHIVE" -C "$DIST_TMP" "macrdna-${VERSION}-macos-arm64"
  (
    cd "$DIST_DIR"
    shasum -a 256 "$(basename "$ARCHIVE")" > "$(basename "$ARCHIVE").sha256"
    cp "$(basename "$ARCHIVE").sha256" SHA256SUMS
  )
  step "Release archive ready: $ARCHIVE"
else
  step "Relocatable macrdna SDK prefix ready: $PREFIX"
fi
