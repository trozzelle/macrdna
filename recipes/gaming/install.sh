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
VKD3D_VERSION="2.14.1"
VKD3D_URL="${MACRDNA_VKD3D_URL:-https://github.com/HansKristian-Work/vkd3d-proton/releases/download/v${VKD3D_VERSION}/vkd3d-proton-${VKD3D_VERSION}.tar.zst}"

usage() {
  cat <<EOF
Usage: install.sh [--prefix <dir>] [--reconfigure] [--dry-run] [-h|--help]

Stage pinned DXVK v${DXVK_VERSION} and vkd3d-proton v${VKD3D_VERSION} DLLs and
install the macrdna-wine launcher into <prefix>/apps/$APP/bin/.

Options:
  --prefix <dir>   MacRDNA SDK prefix (default: \$MACRDNA_HOME or ~/.local/macrdna)
  --reconfigure    re-download and re-extract DXVK and vkd3d-proton archives
  --dry-run        validate the SDK prefix and print the plan; change nothing
  -h, --help       show this help

Environment:
  MACRDNA_HOME          default SDK prefix
  MACRDNA_APP_SRC_DIR   archive cache directory (default: ~/.cache/macrdna/src/$APP)
EOF
}

step() { printf '\n==> %s\n' "$*"; }
note() { printf '    %s\n' "$*"; }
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

case "$PREFIX" in /*) ;; *) PREFIX="$PWD/$PREFIX" ;; esac
PREFIX="${PREFIX%/}"

CACHE="${MACRDNA_APP_SRC_DIR:-$HOME/.cache/macrdna/src/$APP}"
DEST="$PREFIX/apps/$APP/bin"
DLL_ROOT="$PREFIX/apps/$APP/dlls"
ICD="$PREFIX/share/vulkan/icd.d/radeon_icd.json"
RAD_LIB="$PREFIX/lib/libvulkan_radeon.dylib"

[[ -f "$ICD" ]] ||
  die "the MacRDNA Vulkan ICD is missing: $ICD
    Install the SDK runtime first (macrdna runtime install radv, or ./install.sh) or pass --prefix <sdk prefix>."

arch_info="unknown"
if [[ -f "$RAD_LIB" ]] && command -v lipo >/dev/null 2>&1; then
  arch_info="$(lipo -archs "$RAD_LIB" 2>/dev/null || echo unknown)"
fi

if (( dry_run )); then
  step "Dry run ($APP)"
  note "prefix:       $PREFIX"
  note "icd:          $ICD"
  note "radv arches:  $arch_info"
  note "cache:        $CACHE"
  note "dxvk:         v$DXVK_VERSION ($DXVK_URL)"
  note "vkd3d-proton: v$VKD3D_VERSION ($VKD3D_URL)"
  note "install bin:  $DEST/macrdna-wine"
  note "install dlls: $DLL_ROOT/{dxvk,vkd3d-proton}"
  exit 0
fi

command -v curl >/dev/null || die "curl is required"
command -v tar >/dev/null || die "tar is required"

mkdir -p "$CACHE" "$DEST" "$DLL_ROOT/dxvk" "$DLL_ROOT/vkd3d-proton"

step "Fetching DXVK v$DXVK_VERSION"
dxvk_tgz="$CACHE/dxvk-${DXVK_VERSION}.tar.gz"
if [[ ! -f "$dxvk_tgz" || "$reconfigure" -eq 1 ]]; then
  curl -fL --retry 3 -o "$dxvk_tgz.tmp" "$DXVK_URL"
  mv "$dxvk_tgz.tmp" "$dxvk_tgz"
fi
rm -rf "$DLL_ROOT/dxvk" && mkdir -p "$DLL_ROOT/dxvk"
tar -xzf "$dxvk_tgz" --strip-components=1 -C "$DLL_ROOT/dxvk"

step "Fetching vkd3d-proton v$VKD3D_VERSION"
vkd3d_zst="$CACHE/vkd3d-proton-${VKD3D_VERSION}.tar.zst"
if [[ ! -f "$vkd3d_zst" || "$reconfigure" -eq 1 ]]; then
  curl -fL --retry 3 -o "$vkd3d_zst.tmp" "$VKD3D_URL"
  mv "$vkd3d_zst.tmp" "$vkd3d_zst"
fi
rm -rf "$DLL_ROOT/vkd3d-proton" && mkdir -p "$DLL_ROOT/vkd3d-proton"
if command -v zstd >/dev/null 2>&1; then
  zstd -dc "$vkd3d_zst" | tar -xf - --strip-components=1 -C "$DLL_ROOT/vkd3d-proton"
else
  tar --zstd -xf "$vkd3d_zst" --strip-components=1 -C "$DLL_ROOT/vkd3d-proton"
fi

step "Installing macrdna-wine launcher into $DEST/macrdna-wine"
cat > "$DEST/macrdna-wine" <<'WEOF'
#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
APP_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
DLL_ROOT="$APP_ROOT/dlls"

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
[[ -n "$wine_bin" ]] || { echo "macrdna-wine: Wine or CrossOver not found (set MACRDNA_WINE_BIN)" >&2; exit 1; }

if [[ -n "${WINEPREFIX:-}" && -d "$WINEPREFIX/drive_c/windows/system32" ]]; then
  for dll in d3d8.dll d3d9.dll d3d10core.dll d3d11.dll dxgi.dll; do
    [[ -f "$DLL_ROOT/dxvk/x64/$dll" ]] && cp -f "$DLL_ROOT/dxvk/x64/$dll" "$WINEPREFIX/drive_c/windows/system32/"
  done
  for dll in d3d12.dll d3d12core.dll; do
    [[ -f "$DLL_ROOT/vkd3d-proton/x64/$dll" ]] && cp -f "$DLL_ROOT/vkd3d-proton/x64/$dll" "$WINEPREFIX/drive_c/windows/system32/"
  done
  export WINEDLLOVERRIDES="${WINEDLLOVERRIDES:+${WINEDLLOVERRIDES};}d3d8,d3d9,d3d10core,d3d11,d3d12,d3d12core,dxgi=n,b"
fi

exec "$wine_bin" "$@"
WEOF
chmod +x "$DEST/macrdna-wine"

step "Gaming recipe installed"
note "launcher: $DEST/macrdna-wine"
note "radv arches: $arch_info"
