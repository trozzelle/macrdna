#!/usr/bin/env bash
#
# recipes/sd/run.sh — run the installed stable-diffusion.cpp tools on the AMD GPU
# through the MacRDNA SDK (<prefix>/bin/macrdna exec vulkan).
#
# Only <prefix>/apps/sd/bin and <prefix>/bin/macrdna are used.

set -euo pipefail
export PATH="$PATH:${HOMEBREW_PREFIX:+$HOMEBREW_PREFIX/bin:}/opt/homebrew/bin:/usr/local/bin"

APP="sd"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

usage() {
  cat <<'EOF'
Usage: run.sh [--prefix <dir>] [--dry-run] <mode> [-- <tool args...>]

Modes:
  run     sd-cli (image generation; also: cli)
  serve   sd-server (HTTP server; present when the pinned build produced it)

Options:
  --prefix <dir>   MacRDNA SDK prefix (default: $MACRDNA_HOME, else the prefix
                   this script is installed in, else ~/.local/macrdna)
  --dry-run        print the command instead of running it
  -h, --help       show this help

Every other argument goes to the tool unchanged; put `--` before tool options
that collide with the ones above (for example the tool's own --help).

Examples:
  run.sh run -- -m model.safetensors -p "a lighthouse at dusk" -o out.png
  run.sh serve -- -m model.safetensors --listen-port 1234
EOF
}

usage_error() { printf 'run.sh (%s): %s (see --help)\n' "$APP" "$*" >&2; exit 2; }
die() { printf 'run.sh (%s): error: %s\n' "$APP" "$*" >&2; exit 1; }

# Prefix: --prefix, then $MACRDNA_HOME, then the prefix this script is installed
# in (<prefix>/libexec/macrdna/recipes/sd), then ~/.local/macrdna.
default_prefix() {
  if [[ -n "${MACRDNA_HOME:-}" ]]; then printf '%s\n' "$MACRDNA_HOME"; return; fi
  local installed
  installed="$(if cd "$SCRIPT_DIR/../../../.." 2>/dev/null; then pwd; fi)"
  if [[ -n "$installed" && -x "$installed/bin/macrdna" ]]; then printf '%s\n' "$installed"; return; fi
  printf '%s\n' "$HOME/.local/macrdna"
}

PREFIX=""
dry_run=0
mode=""
passthrough=()

while (( $# )); do
  case "$1" in
    --prefix) [[ $# -ge 2 && -n "$2" ]] || usage_error "--prefix needs a directory"; PREFIX="$2"; shift 2 ;;
    --prefix=*) PREFIX="${1#--prefix=}"; shift ;;
    --dry-run) dry_run=1; shift ;;
    -h|--help) usage; exit 0 ;;
    --) shift; passthrough+=("$@"); break ;;
    run|cli|serve)
      if [[ -z "$mode" ]]; then mode="$1"; else passthrough+=("$1"); fi
      shift ;;
    *)
      if [[ -z "$mode" ]]; then usage_error "unknown mode or option: $1"; fi
      passthrough+=("$1"); shift ;;
  esac
done

[[ -n "$mode" ]] || { usage >&2; exit 2; }
[[ -n "$PREFIX" ]] || PREFIX="$(default_prefix)"
case "$PREFIX" in /*) ;; *) PREFIX="$PWD/$PREFIX" ;; esac
PREFIX="${PREFIX%/}"

MACRDNA="$PREFIX/bin/macrdna"
BIN="$PREFIX/apps/$APP/bin"

case "$mode" in
  run|cli) tool=sd-cli ;;
  serve) tool=sd-server ;;
esac

cmd=("$MACRDNA" exec vulkan -- "$BIN/$tool" ${passthrough[@]+"${passthrough[@]}"})
if (( dry_run )); then
  printf '%q ' "${cmd[@]}"; printf '\n'
  exit 0
fi
[[ -x "$MACRDNA" ]] || die "$MACRDNA not found; install the MacRDNA SDK or pass --prefix"
[[ -x "$BIN/$tool" ]] || die "$BIN/$tool is not installed; run: $MACRDNA app install $APP"
exec "${cmd[@]}"
