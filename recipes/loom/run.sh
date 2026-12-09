#!/usr/bin/env bash
#
# recipes/loom/run.sh — run the installed amdf-info and loom-serve against the
# AMD GPU through the MacRDNA SDK (<prefix>/bin/macrdna exec hip, which exports
# the daemon socket and library paths).
#
# Only <prefix>/apps/loom/bin and <prefix>/bin/macrdna are used.

set -euo pipefail
export PATH="$PATH:${HOMEBREW_PREFIX:+$HOMEBREW_PREFIX/bin:}/opt/homebrew/bin:/usr/local/bin"

APP="loom"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

usage() {
  cat <<'EOF'
Usage: run.sh [--prefix <dir>] [--dry-run] <mode> [options] [-- <tool args...>]

Modes:
  info                  amdf-info --activate --details (GPU inventory)
  serve                 loom-serve
  run <tool> [args...]  any installed tool: amdf-info or loom-serve

Options:
  --prefix <dir>        MacRDNA SDK prefix (default: $MACRDNA_HOME, else the
                        prefix this script is installed in, else ~/.local/macrdna)
  --dry-run             print the command instead of running it
  --model <dir>         (serve) Loom model package directory
  -h, --help            show this help

serve adds --device='amdgpu://?completion_spin_ns=4294967295' and
--pool_backing=fixed unless you pass your own --device or --pool_backing.
Every other argument goes to the tool unchanged.

Examples:
  run.sh info
  run.sh serve --model ./my-loom-model
  run.sh serve --model ./my-loom-model -- --port=8080
  run.sh run amdf-info --activate --details
EOF
}

usage_error() { printf 'run.sh (%s): %s (see --help)\n' "$APP" "$*" >&2; exit 2; }
die() { printf 'run.sh (%s): error: %s\n' "$APP" "$*" >&2; exit 1; }

# Prefix: --prefix, then $MACRDNA_HOME, then the prefix this script is installed
# in (<prefix>/libexec/macrdna/recipes/loom), then ~/.local/macrdna.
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
model=""
passthrough=()

while (( $# )); do
  case "$1" in
    --prefix) [[ $# -ge 2 && -n "$2" ]] || usage_error "--prefix needs a directory"; PREFIX="$2"; shift 2 ;;
    --prefix=*) PREFIX="${1#--prefix=}"; shift ;;
    --dry-run) dry_run=1; shift ;;
    -h|--help) usage; exit 0 ;;
    --model) [[ $# -ge 2 ]] || usage_error "--model needs a directory"; model="$2"; shift 2 ;;
    --model=*) model="${1#--model=}"; shift ;;
    --) shift; passthrough+=("$@"); break ;;
    info|serve|run)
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

# launch <tool> <args...>: run one installed tool through `macrdna exec drm`.
launch() {
  local tool="$1"; shift
  local cmd=("$MACRDNA" exec drm -- "$BIN/$tool" "$@")
  if (( dry_run )); then
    printf '%q ' "${cmd[@]}"; printf '\n'
    return 0
  fi
  [[ -x "$MACRDNA" ]] || die "$MACRDNA not found; install the MacRDNA SDK or pass --prefix"
  [[ -x "$BIN/$tool" ]] || die "$BIN/$tool is not installed; run: $MACRDNA app install $APP"
  exec "${cmd[@]}"
}

has_flag() {
  local flag="$1" arg
  for arg in ${passthrough[@]+"${passthrough[@]}"}; do
    [[ "$arg" == "$flag" || "$arg" == "$flag="* ]] && return 0
  done
  return 1
}

case "$mode" in
  info)
    if (( ${#passthrough[@]} )); then
      launch amdf-info "${passthrough[@]}"
    else
      launch amdf-info --activate --details
    fi
    ;;
  serve)
    [[ -n "$model" ]] || has_flag --model || usage_error "serve needs --model <dir>"
    args=()
    [[ -z "$model" ]] || args+=("--model=$model")
    has_flag --device || args+=('--device=amdgpu://?completion_spin_ns=4294967295')
    has_flag --pool_backing || args+=(--pool_backing=fixed)
    launch loom-serve "${args[@]}" ${passthrough[@]+"${passthrough[@]}"}
    ;;
  run)
    (( ${#passthrough[@]} )) || usage_error "run needs a tool name (amdf-info or loom-serve)"
    tool="${passthrough[0]}"
    case "$tool" in
      amdf-info|loom-serve) ;;
      *) usage_error "unknown tool: $tool (expected amdf-info or loom-serve)" ;;
    esac
    set -- "${passthrough[@]}"
    shift
    launch "$tool" "$@"
    ;;
esac
