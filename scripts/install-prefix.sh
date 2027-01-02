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
RADV_UNIVERSAL=0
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
  --radv-universal    Build RADV as universal arm64 + x86_64 libraries (make radv-universal)
                      for Rosetta 2 Wine/CrossOver; with --stage-existing, require such a build
  --dist-dir DIR      Produce clean release archive in DIR (omits source_root)
  --version VER       Override version string (default: git describe or 0.1.0-dev)
  -h, --help          Show this help

An existing universal RADV build (make radv-universal) is staged with its x86_64
slices intact, also with --only-extra radv --stage-existing.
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
    --radv-universal) RADV_UNIVERSAL=1; shift ;;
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

# Space-separated architectures of a Mach-O file (several for a universal file);
# empty for anything that is not a Mach-O.
macho_archs() { lipo -archs "$1" 2>/dev/null || true; }

macho_has_arch() {
  local archs
  archs=" $(macho_archs "$1") "
  [[ "$archs" == *" $2 "* ]]
}

# True when `make radv-universal` produced the RADV build: every RADV client library
# under build/radv/install/lib carries an x86_64 slice (a plain `make radv` rewrites
# them arm64-only).
radv_build_is_universal() {
  local name
  for name in libvulkan_radeon libmacrdna_wsi_metal libdrm_mlg libmlg_drm libmacrdna_metal; do
    macho_has_arch "$ROOT/build/radv/install/lib/$name.dylib" x86_64 || return 1
  done
}

if (( RADV_UNIVERSAL )) && ! has_extra "radv"; then
  die "--radv-universal needs the radv runtime (drop --no-radv, or include radv in --extra/--only-extra)"
fi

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
    core_targets=(macrdnad macrdna-probe macrdna-stat libdrm-mlg metal display-agent)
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
    if (( RADV_UNIVERSAL )); then
      step "Building universal arm64 + x86_64 Mesa 26.2.4 RADV Vulkan ICD"
      make -C "$ROOT" radv-universal
    else
      step "Building Mesa 26.2.4 RADV Vulkan ICD"
      make -C "$ROOT" radv
    fi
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

if (( RADV_UNIVERSAL )) && ! radv_build_is_universal; then
  die "--radv-universal: build/radv/install/lib has no universal arm64 + x86_64 RADV libraries (run: make radv-universal)"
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

# LC_RPATH entries of one architecture slice. Paths may contain spaces, so only the
# trailing " (offset N)" annotation is stripped. Without -arch, otool prints every
# slice of a universal file back to back, so the slice is always named.
macho_rpaths() {
  otool -arch "$2" -l "$1" | awk '
    /cmd LC_RPATH/ { f = 1; next }
    f && /^[[:space:]]*path / {
      sub(/^[[:space:]]*path /, "")
      sub(/ \(offset [0-9]+\)$/, "")
      if (!seen[$0]++) print
      f = 0
    }'
}

# Linked libraries of one architecture slice, from line $3 of `otool -L` on (line 1
# names the file; for a dylib line 2 is its own install name).
macho_deps() {
  otool -arch "$2" -L "$1" | sed -n "${3:-2},\$p" | sed -E 's/^[[:space:]]+//; s/ \(compatibility version .*$//'
}

# Make a Mach-O load from the prefix: @rpath install name, a single relative LC_RPATH,
# and @rpath references to every library staged in <prefix>/lib. install_name_tool
# edits every slice of a universal file in one pass, so each edit works from the
# distinct entries found across all slices.
relocate_macho() {
  local target="$1" kind="$2" rel_rpath="$3"
  local archs arch rpaths rp deps dep base start_line=2
  [[ "$kind" == "dylib" ]] && start_line=3
  archs="$(macho_archs "$target")"
  [[ -n "$archs" ]] || die "cannot read the Mach-O architectures of $target"
  chmod u+w "$target"
  if [[ "$kind" == "dylib" ]]; then
    install_name_tool -id "@rpath/$(basename "$target")" "$target"
  fi
  rpaths="$(for arch in $archs; do macho_rpaths "$target" "$arch"; done | sort -u)"
  while IFS= read -r rp; do
    [[ -n "$rp" ]] || continue
    case "$rp" in
      @loader_path*|@executable_path*) ;;
      *) install_name_tool -delete_rpath "$rp" "$target" 2>/dev/null || true ;;
    esac
  done <<<"$rpaths"
  if ! grep -qxF -- "$rel_rpath" <<<"$rpaths"; then
    install_name_tool -add_rpath "$rel_rpath" "$target" 2>/dev/null || true
  fi
  deps="$(for arch in $archs; do macho_deps "$target" "$arch" "$start_line"; done | sort -u)"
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
  done <<<"$deps"
  codesign --force --sign - "$target" 2>/dev/null || true
}

# Check every slice of a Mach-O: no absolute dependency, no absolute LC_RPATH.
verify_macho_relocation() {
  local target="$1" kind="$2"
  local start_line=2
  [[ "$kind" == "dylib" ]] && start_line=3
  local archs arch bad=0 dep base rp
  archs="$(macho_archs "$target")"
  if [[ -z "$archs" ]]; then
    echo "install-prefix: cannot read the Mach-O architectures of $target" >&2
    return 1
  fi
  for arch in $archs; do
    while IFS= read -r dep; do
      [[ -n "$dep" ]] || continue
      case "$dep" in
        /System/*|/usr/lib/*|@rpath/*|@loader_path/*|@executable_path/*) ;;
        /opt/homebrew/*|/usr/local/*)
          # Allowed only for external system/Homebrew libraries not staged inside prefix
          base="$(basename "$dep")"
          if [[ -e "$PREFIX/lib/$base" ]]; then
            echo "install-prefix: non-relocated dep in $target ($arch): $dep" >&2
            bad=1
          fi
          ;;
        *)
          echo "install-prefix: disallowed absolute dep in $target ($arch): $dep" >&2
          bad=1
          ;;
      esac
    done < <(macho_deps "$target" "$arch" "$start_line")
    while IFS= read -r rp; do
      [[ -n "$rp" ]] || continue
      case "$rp" in
        @loader_path*|@executable_path*) ;;
        *)
          echo "install-prefix: non-relocatable LC_RPATH in $target ($arch): $rp" >&2
          bad=1
          ;;
      esac
    done < <(macho_rpaths "$target" "$arch")
  done
  return "$bad"
}

if (( STAGE_CORE )); then
  step "Staging core binaries, dylibs, and public SDK headers"
  [[ -x "$ROOT/build/macrdnad" ]] && stage_exec core "$ROOT/build/macrdnad" "libexec/macrdna/macrdnad"
  [[ -x "$ROOT/build/macrdna-probe" ]] && stage_exec core "$ROOT/build/macrdna-probe" "libexec/macrdna/macrdna-probe"
  [[ -x "$ROOT/build/macrdna-display-agent" ]] && stage_exec core "$ROOT/build/macrdna-display-agent" "libexec/macrdna/macrdna-display-agent"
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
  radv_lib="$ROOT/build/radv/install/lib"
  if [[ -e "$radv_lib/libvulkan_radeon.dylib" ]]; then
    step "Staging Mesa RADV Vulkan ICD"
    stage_exec radv "$radv_lib/libvulkan_radeon.dylib" "lib/libvulkan_radeon.dylib"
    [[ -f "$radv_lib/libmacrdna_wsi_metal.dylib" ]] && \
      stage_exec radv "$radv_lib/libmacrdna_wsi_metal.dylib" "lib/libmacrdna_wsi_metal.dylib"
    if radv_build_is_universal; then
      # The x86_64 driver is loaded into Rosetta 2 Wine/CrossOver processes together with
      # these libraries, so the universal copies replace the arm64-only ones staged with
      # the core runtime.
      step "Staging universal arm64 + x86_64 client libraries (Rosetta 2 Wine/CrossOver)"
      for name in libdrm_mlg libmlg_drm libmacrdna_metal; do
        stage_exec radv "$radv_lib/$name.dylib" "lib/$name.dylib"
      done
    elif (( ! STAGE_CORE )); then
      # --only-extra radv has no core stage to supply the libraries the ICD and
      # the presenter load through @rpath, so it carries its own copies.
      for name in libmacrdna_metal libdrm_mlg libmlg_drm; do
        if [[ -f "$radv_lib/$name.dylib" ]]; then
          stage_exec radv "$radv_lib/$name.dylib" "lib/$name.dylib"
        fi
      done
    fi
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
