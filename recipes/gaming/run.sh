#!/usr/bin/env bash
#
# recipes/gaming/run.sh — launch Windows games via CrossOver/Wine + DXVK/vkd3d-proton
# against MacRDNA's universal Mesa RADV Vulkan ICD through `macrdna exec vulkan`.

set -euo pipefail

APP="gaming"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

usage() {
  cat <<EOF
Usage: run.sh [--prefix <dir>] [--dry-run] [--bottle <WINEPREFIX>] [--wine <path>]
              [--output <DP-1|auto>] [--mode <fullscreen|windowed>]
              [--] <exe_or_wine_args...>

Launch a Windows Direct3D/Vulkan game on the AMD GPU through macrdna exec vulkan.
Defaults to Mac-screen zero-copy Metal WSI presentation; pass --output to scan out
directly on a monitor wired to the AMD GPU.

Options:
  --prefix <dir>      MacRDNA SDK prefix (default: \$MACRDNA_HOME, else installed
                      prefix, else ~/.local/macrdna)
  --dry-run           print the command instead of running it
  --bottle <dir>      Wine prefix / CrossOver bottle path (sets WINEPREFIX)
  --wine <path>       Wine executable path (sets MACRDNA_WINE_BIN)
  --output <conn>     Direct GPU scanout connector (e.g. DP-1 or auto)
  --mode <mode>       Direct scanout mode: fullscreen or windowed
  -h, --help          show this help
EOF
}

usage_error() { printf 'run.sh (%s): %s (see --help)\n' "$APP" "$*" >&2; exit 2; }

default_prefix() {
  if [[ -n "${MACRDNA_HOME:-}" ]]; then printf '%s\n' "$MACRDNA_HOME"; return; fi
  local installed
  installed="$(cd "$SCRIPT_DIR/../../../.." 2>/dev/null && pwd || true)"
  if [[ -n "$installed" && -x "$installed/bin/macrdna" ]]; then printf '%s\n' "$installed"; return; fi
  printf '%s\n' "$HOME/.local/macrdna"
}

PREFIX=""
dry_run=0
wsi_args=()
while (( $# )); do
  case "$1" in
    --prefix)
      [[ $# -ge 2 && -n "$2" ]] || usage_error "--prefix needs a directory"
      PREFIX="$2"; shift 2 ;;
    --prefix=*) PREFIX="${1#--prefix=}"; shift ;;
    --dry-run) dry_run=1; shift ;;
    --bottle)
      [[ $# -ge 2 && -n "$2" ]] || usage_error "--bottle needs a directory"
      export WINEPREFIX="$2"; shift 2 ;;
    --wine)
      [[ $# -ge 2 && -n "$2" ]] || usage_error "--wine needs a path"
      export MACRDNA_WINE_BIN="$2"; shift 2 ;;
    --output)
      [[ $# -ge 2 && -n "$2" ]] || usage_error "--output needs a connector"
      wsi_args+=(--output "$2"); shift 2 ;;
    --mode)
      [[ $# -ge 2 && -n "$2" ]] || usage_error "--mode needs fullscreen or windowed"
      wsi_args+=(--mode "$2"); shift 2 ;;
    --) shift; break ;;
    -h|--help) usage; exit 0 ;;
    -*) usage_error "unknown option: $1" ;;
    *) break ;;
  esac
done

(( $# > 0 )) || usage_error "missing executable or wine arguments"

[[ -n "$PREFIX" ]] || PREFIX="$(default_prefix)"
case "$PREFIX" in /*) ;; *) PREFIX="$PWD/$PREFIX" ;; esac
PREFIX="${PREFIX%/}"

MACRDNA_BIN="$PREFIX/bin/macrdna"
LAUNCHER="$PREFIX/apps/$APP/bin/macrdna-wine"
[[ -x "$MACRDNA_BIN" ]] || { echo "run.sh ($APP): macrdna CLI not found: $MACRDNA_BIN" >&2; exit 1; }
[[ -x "$LAUNCHER" ]] || { echo "run.sh ($APP): gaming recipe not installed ($LAUNCHER). Run: macrdna app install gaming" >&2; exit 1; }

cmd=("$MACRDNA_BIN" exec vulkan "${wsi_args[@]}" -- "$LAUNCHER" "$@")
if (( dry_run )); then
  printf '%q ' "${cmd[@]}"
  printf '\n'
  exit 0
fi
exec "${cmd[@]}"
