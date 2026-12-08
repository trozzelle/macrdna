#!/usr/bin/env bash
#
# recipes/gaming/install.sh — fetch pinned DXVK and vkd3d-proton release DLLs
# and install the macrdna-wine launcher into <prefix>/apps/gaming/bin/.
#
# Consumes only an installed MacRDNA SDK prefix; never reads a source or build tree.

set -euo pipefail
export PATH="$PATH:${HOMEBREW_PREFIX:+$HOMEBREW_PREFIX/bin:}/opt/homebrew/bin:/usr/local/bin"

APP="gaming"
DXVK_VERSION="2.6.1"
DXVK_URL="${MACRDNA_DXVK_URL:-https://github.com/doitsujin/dxvk/releases/download/v${DXVK_VERSION}/dxvk-${DXVK_VERSION}.tar.gz}"
DXVK_SHA256="${MACRDNA_DXVK_SHA256:-7ee0bef415910c943d3bda47d9d6821b9c8ca7a74f1e9f6151707d268cf3ce7f}"
VKD3D_VERSION="2.14.1"
VKD3D_URL="${MACRDNA_VKD3D_URL:-https://github.com/HansKristian-Work/vkd3d-proton/releases/download/v${VKD3D_VERSION}/vkd3d-proton-${VKD3D_VERSION}.tar.zst}"
VKD3D_SHA256="${MACRDNA_VKD3D_SHA256:-ac70ccfe01d610b51ca67a0a44e4f24f5da29c665facc0c2faf47e0818d23168}"
# Client libraries a Wine process loads from the SDK; Rosetta 2 (x86_64) Wine needs an
# x86_64 slice in each of them.
CLIENT_LIBS=(libvulkan_radeon libmacrdna_wsi_metal libdrm_mlg libmlg_drm libmacrdna_metal)

usage() {
  cat <<EOF
Usage: install.sh [--prefix <dir>] [--reconfigure] [--dry-run] [-h|--help]

Stage pinned DXVK v${DXVK_VERSION} and vkd3d-proton v${VKD3D_VERSION} DLLs (SHA-256 verified)
and install the macrdna-wine launcher into <prefix>/apps/$APP/bin/.

Options:
  --prefix <dir>   MacRDNA SDK prefix (default: \$MACRDNA_HOME or ~/.local/macrdna)
  --reconfigure    re-download and re-extract DXVK and vkd3d-proton archives
  --dry-run        validate the SDK prefix and print the plan; change nothing
  -h, --help       show this help

Environment:
  MACRDNA_HOME          default SDK prefix
  MACRDNA_APP_SRC_DIR   archive cache directory (default: ~/.cache/macrdna/src/$APP)
  MACRDNA_DXVK_URL, MACRDNA_VKD3D_URL
                        archive locations (a mirror or a file:// URL)
  MACRDNA_DXVK_SHA256, MACRDNA_VKD3D_SHA256
                        SHA-256 the archives must match (default: the pinned releases;
                        set them together with a different archive URL)

Needs: curl, tar, shasum and zstd (brew install zstd).
EOF
}

step() { printf '\n==> %s\n' "$*"; }
note() { printf '    %s\n' "$*"; }
warn() { printf 'install.sh (%s): warning: %s\n' "$APP" "$*" >&2; }
die() { printf '\ninstall.sh (%s): error: %s\n' "$APP" "$*" >&2; exit 1; }
usage_error() { printf 'install.sh (%s): %s (see --help)\n' "$APP" "$*" >&2; exit 2; }

PREFIX="${MACRDNA_HOME:-$HOME/.local/macrdna}"
dry_run=0
reconfigure=0
while (( $# )); do
  case "$1" in
    --prefix)
      [[ $# -ge 2 && -n "$2" ]] || usage_error "--prefix needs a directory"
      PREFIX="$2"; shift 2 ;;
    --prefix=*) PREFIX="${1#--prefix=}"; [[ -n "$PREFIX" ]] || usage_error "--prefix needs a directory"; shift ;;
    --reconfigure) reconfigure=1; shift ;;
    --dry-run) dry_run=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) usage_error "unknown argument: $1" ;;
  esac
done

[[ "$DXVK_SHA256" =~ ^[0-9a-fA-F]{64}$ ]] || usage_error "MACRDNA_DXVK_SHA256 must be a SHA-256 digest (64 hex digits)"
[[ "$VKD3D_SHA256" =~ ^[0-9a-fA-F]{64}$ ]] || usage_error "MACRDNA_VKD3D_SHA256 must be a SHA-256 digest (64 hex digits)"
DXVK_SHA256="$(printf '%s' "$DXVK_SHA256" | tr 'A-F' 'a-f')"
VKD3D_SHA256="$(printf '%s' "$VKD3D_SHA256" | tr 'A-F' 'a-f')"

case "$PREFIX" in /*) ;; *) PREFIX="$PWD/$PREFIX" ;; esac
PREFIX="${PREFIX%/}"

CACHE="${MACRDNA_APP_SRC_DIR:-$HOME/.cache/macrdna/src/$APP}"
DEST="$PREFIX/apps/$APP/bin"
DLL_ROOT="$PREFIX/apps/$APP/dlls"
ICD="$PREFIX/share/vulkan/icd.d/radeon_icd.json"

[[ -f "$ICD" ]] ||
  die "the MacRDNA Vulkan ICD is missing: $ICD
    Install the SDK runtime first (macrdna runtime install radv, or ./install.sh) or pass --prefix <sdk prefix>."

# Architectures of the driver and its client libraries; list the ones without an x86_64 slice.
arch_info="unknown"
x86_gaps=()
for name in "${CLIENT_LIBS[@]}"; do
  if [[ ! -f "$PREFIX/lib/$name.dylib" ]]; then
    x86_gaps+=("$name (not installed)")
    continue
  fi
  lib_archs="unknown"
  if command -v lipo >/dev/null 2>&1; then
    lib_archs="$(lipo -archs "$PREFIX/lib/$name.dylib" 2>/dev/null || echo unknown)"
  fi
  [[ "$name" != libvulkan_radeon ]] || arch_info="$lib_archs"
  case " $lib_archs " in
    *" x86_64 "*) ;;
    *) x86_gaps+=("$name") ;;
  esac
done
if (( ${#x86_gaps[@]} )); then
  warn "no x86_64 slice for: ${x86_gaps[*]}
    Rosetta 2 (x86_64) Wine and CrossOver cannot use the RADV driver without them; native
    arm64 WoW64 Wine is unaffected. Rebuild the SDK with 'make radv-universal' and stage it
    again (see the gaming recipe README)."
fi

missing_tools=()
for tool in curl tar shasum zstd; do
  command -v "$tool" >/dev/null 2>&1 || missing_tools+=("$tool")
done
if (( ${#missing_tools[@]} )); then
  tools_msg="required tool(s) not found: ${missing_tools[*]} (zstd: brew install zstd)"
  if (( dry_run )); then warn "$tools_msg; an install would stop here"; else die "$tools_msg"; fi
fi

if (( dry_run )); then
  step "Dry run ($APP)"
  note "prefix:       $PREFIX"
  note "icd:          $ICD"
  note "radv arches:  $arch_info"
  note "cache:        $CACHE"
  note "dxvk:         v$DXVK_VERSION ($DXVK_URL)"
  note "              sha256 $DXVK_SHA256"
  note "vkd3d-proton: v$VKD3D_VERSION ($VKD3D_URL)"
  note "              sha256 $VKD3D_SHA256"
  note "install bin:  $DEST/macrdna-wine"
  note "install dlls: $DLL_ROOT/{dxvk,vkd3d-proton}"
  exit 0
fi

# Downloads and the launcher are written to .tmp files first; remove whatever is left
# of them when the script stops, however it stops.
tmp_paths=()
cleanup() { (( ${#tmp_paths[@]} == 0 )) || rm -rf "${tmp_paths[@]}"; }
trap cleanup EXIT

sha256_of() { shasum -a 256 "$1" | awk '{print $1}'; }

# fetch_verified <label> <url> <archive> <sha256>: leave a copy of the archive at
# <archive> whose SHA-256 matches, reusing the cached copy when it still does.
fetch_verified() {
  local label="$1" url="$2" archive="$3" want="$4" got
  if [[ -f "$archive" && "$reconfigure" -eq 0 ]]; then
    got="$(sha256_of "$archive")"
    if [[ "$got" == "$want" ]]; then
      note "using cached ${archive##*/} (SHA-256 verified)"
      return 0
    fi
    note "cached ${archive##*/} does not match its SHA-256; downloading it again"
  fi
  tmp_paths+=("$archive.tmp")
  curl -fL --retry 3 -o "$archive.tmp" "$url" || die "could not download $label from $url"
  got="$(sha256_of "$archive.tmp")"
  [[ "$got" == "$want" ]] ||
    die "$label SHA-256 mismatch for $url
    expected $want
    got      $got"
  mv -f "$archive.tmp" "$archive"
  note "downloaded ${archive##*/} (SHA-256 verified)"
}

mkdir -p "$CACHE"

step "Fetching DXVK v$DXVK_VERSION"
dxvk_tgz="$CACHE/dxvk-${DXVK_VERSION}.tar.gz"
fetch_verified "DXVK" "$DXVK_URL" "$dxvk_tgz" "$DXVK_SHA256"

step "Fetching vkd3d-proton v$VKD3D_VERSION"
vkd3d_zst="$CACHE/vkd3d-proton-${VKD3D_VERSION}.tar.zst"
fetch_verified "vkd3d-proton" "$VKD3D_URL" "$vkd3d_zst" "$VKD3D_SHA256"

step "Extracting DLLs into $DLL_ROOT"
mkdir -p "$DEST" "$DLL_ROOT"
rm -rf "$DLL_ROOT/dxvk" "$DLL_ROOT/vkd3d-proton"
mkdir -p "$DLL_ROOT/dxvk" "$DLL_ROOT/vkd3d-proton"
tar -xzf "$dxvk_tgz" --strip-components=1 -C "$DLL_ROOT/dxvk" ||
  die "could not extract $dxvk_tgz"
zstd -dc "$vkd3d_zst" | tar -xf - --strip-components=1 -C "$DLL_ROOT/vkd3d-proton" ||
  die "could not extract $vkd3d_zst"
for dll in dxvk/x64/d3d11.dll dxvk/x64/dxgi.dll vkd3d-proton/x64/d3d12.dll; do
  [[ -f "$DLL_ROOT/$dll" ]] || die "unexpected archive layout: $DLL_ROOT/$dll is missing after extraction"
done

step "Installing macrdna-wine launcher into $DEST/macrdna-wine"
launcher_tmp="$DEST/macrdna-wine.tmp"
tmp_paths+=("$launcher_tmp")
cat > "$launcher_tmp" <<'WEOF'
#!/usr/bin/env bash
#
# macrdna-wine — run Wine or CrossOver with DXVK and vkd3d-proton staged into the Wine
# prefix. Installed by the MacRDNA gaming recipe and started by its run.sh.

set -euo pipefail
export PATH="$PATH:${HOMEBREW_PREFIX:+$HOMEBREW_PREFIX/bin:}/opt/homebrew/bin:/usr/local/bin"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
APP_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
DLL_ROOT="$APP_ROOT/dlls"

die() { echo "macrdna-wine: $*" >&2; exit 1; }

wine_bin="${MACRDNA_WINE_BIN:-}"
if [[ -z "$wine_bin" ]]; then
  for cand in \
    "/Applications/CrossOver.app/Contents/SharedSupport/CrossOver/bin/wine" \
    "/opt/homebrew/bin/wine64" \
    "/opt/homebrew/bin/wine" \
    "/usr/local/bin/wine64" \
    "/usr/local/bin/wine"; do
    if [[ -x "$cand" ]]; then wine_bin="$cand"; break; fi
  done
fi
[[ -n "$wine_bin" ]] || wine_bin="$(command -v wine64 || command -v wine || true)"
[[ -n "$wine_bin" ]] || die "Wine or CrossOver not found (set MACRDNA_WINE_BIN)"
case "$wine_bin" in
  */*) ;;
  *) wine_bin="$(command -v "$wine_bin" || true)" ;;
esac
[[ -n "$wine_bin" && -x "$wine_bin" ]] || die "Wine executable not found or not executable: ${MACRDNA_WINE_BIN:-wine}"

wine_prefix="${WINEPREFIX:-$HOME/.wine}"
sys32="$wine_prefix/drive_c/windows/system32"
syswow64="$wine_prefix/drive_c/windows/syswow64"

# An explicit prefix that Wine has not created yet is initialized here so its DLLs can
# be staged before the first launch; the default prefix is left to Wine.
if [[ -n "${WINEPREFIX:-}" && ! -d "$sys32" ]]; then
  "$wine_bin" wineboot -u || die "could not initialize the Wine prefix: $wine_prefix"
fi

# Copy the DLLs in <dir> into <dest> unless an identical copy is already there.
stage_dlls() {
  local dir="$1" dest="$2" dll
  for dll in "$dir"/*.dll; do
    [[ -f "$dll" ]] || continue
    cmp -s "$dll" "$dest/${dll##*/}" || cp -f "$dll" "$dest/"
  done
}

if [[ -d "$sys32" ]]; then
  stage_dlls "$DLL_ROOT/dxvk/x64" "$sys32"
  stage_dlls "$DLL_ROOT/vkd3d-proton/x64" "$sys32"
  # 32-bit games run through WoW64 and load the 32-bit builds from syswow64.
  if [[ -d "$syswow64" ]]; then
    stage_dlls "$DLL_ROOT/dxvk/x32" "$syswow64"
    stage_dlls "$DLL_ROOT/vkd3d-proton/x86" "$syswow64"
  fi
  export WINEDLLOVERRIDES="${WINEDLLOVERRIDES:+${WINEDLLOVERRIDES};}d3d8,d3d9,d3d10core,d3d11,d3d12,d3d12core,dxgi=n,b"
fi

exec "$wine_bin" "$@"
WEOF
chmod +x "$launcher_tmp"
mv -f "$launcher_tmp" "$DEST/macrdna-wine"

step "Gaming recipe installed"
note "launcher: $DEST/macrdna-wine"
note "dlls:     $DLL_ROOT/{dxvk,vkd3d-proton}"
note "radv arches: $arch_info"
