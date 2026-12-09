#!/usr/bin/env bash
#
# recipes/llama/run.sh — run the installed llama.cpp tools on the AMD GPU through
# the MacRDNA SDK (<prefix>/bin/macrdna exec vulkan).
#
# Only <prefix>/apps/llama/bin and <prefix>/bin/macrdna are used.

set -euo pipefail
export PATH="$PATH:${HOMEBREW_PREFIX:+$HOMEBREW_PREFIX/bin:}/opt/homebrew/bin:/usr/local/bin"

APP="llama"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

usage() {
  cat <<'EOF'
Usage: run.sh [--prefix <dir>] [--dry-run] <mode> [options] [-- <tool args...>]

Modes:
  run       llama-cli (interactive/one-shot generation)
  serve     llama-server (OpenAI-compatible HTTP server)
  bench     llama-bench
  test-ops  test-backend-ops (ADD, MUL_MAT) and test-backend-sched-inputs

Options:
  --prefix <dir>     MacRDNA SDK prefix (default: $MACRDNA_HOME, else the prefix
                     this script is installed in, else ~/.local/macrdna)
  --dry-run          print the command instead of running it
  -m, --model <gguf> model file (run, serve, bench)
  --dev <devices>    llama.cpp devices (default: Vulkan0)
                       Vulkan0        AMD GPU only
                       Vulkan0,MTL0   AMD GPU + Apple GPU, split by layer
  --hetero           shorthand for --dev Vulkan0,MTL0
  --ts <amd>,<mac>   tensor split across the devices (e.g. 3,1); layer split
                     (-sm layer) is added automatically for several devices
  --ngl <n>          GPU layers (default: 99)
  -h, --help         show this help

Arguments after the mode that are not recognized, and everything after `--`,
go to the tool unchanged.

Examples:
  run.sh bench -m model.gguf
  run.sh bench --dev Vulkan0,MTL0 --ts 3,1 -m model.gguf
  run.sh serve -m model.gguf -- --port 8080 -c 8192
  run.sh run -m model.gguf -- -p "Hello" -n 64
  run.sh test-ops
EOF
}

usage_error() { printf 'run.sh (%s): %s (see --help)\n' "$APP" "$*" >&2; exit 2; }
die() { printf 'run.sh (%s): error: %s\n' "$APP" "$*" >&2; exit 1; }

# Prefix: --prefix, then $MACRDNA_HOME, then the prefix this script is installed
# in (<prefix>/libexec/macrdna/recipes/llama), then ~/.local/macrdna.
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
dev="Vulkan0"
ts=""
ngl=99
passthrough=()

while (( $# )); do
  case "$1" in
    --prefix) [[ $# -ge 2 && -n "$2" ]] || usage_error "--prefix needs a directory"; PREFIX="$2"; shift 2 ;;
    --prefix=*) PREFIX="${1#--prefix=}"; shift ;;
    --dry-run) dry_run=1; shift ;;
    -h|--help) usage; exit 0 ;;
    -m|--model) [[ $# -ge 2 ]] || usage_error "$1 needs a file"; model="$2"; shift 2 ;;
    --dev) [[ $# -ge 2 ]] || usage_error "--dev needs a device list"; dev="$2"; shift 2 ;;
    --hetero) dev="Vulkan0,MTL0"; shift ;;
    --ts) [[ $# -ge 2 ]] || usage_error "--ts needs a split such as 3,1"; ts="$2"; shift 2 ;;
    --ngl) [[ $# -ge 2 ]] || usage_error "--ngl needs a number"; ngl="$2"; shift 2 ;;
    --) shift; passthrough+=("$@"); break ;;
    run|serve|bench|test-ops)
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

device_args=()
build_device_args() {
  local eff_dev="$dev"
  local eff_ts="$ts"
  if [[ "$mode" == "bench" ]]; then
    # llama-bench uses ',' to sweep separate configs and '/' to combine devices in one run.
    eff_dev="${dev//,//}"
    eff_ts="${ts//,//}"
  fi
  device_args=(-dev "$eff_dev" -ngl "$ngl")
  if [[ "$dev" == *,* || "$dev" == */* ]]; then device_args+=(-sm layer); fi
  if [[ -n "$eff_ts" ]]; then device_args+=(-ts "$eff_ts"); fi
}

need_model() { [[ -n "$model" ]] || usage_error "$mode needs --model <gguf>"; }

# launch <tool> <args...>: run one installed tool through `macrdna exec vulkan`.
launch() {
  local tool="$1"; shift
  local cmd=("$MACRDNA" exec vulkan -- "$BIN/$tool" "$@")
  if (( dry_run )); then
    printf '%q ' "${cmd[@]}"; printf '\n'
    return 0
  fi
  [[ -x "$MACRDNA" ]] || die "$MACRDNA not found; install the MacRDNA SDK or pass --prefix"
  [[ -x "$BIN/$tool" ]] || die "$BIN/$tool is not installed; run: $MACRDNA app install $APP"
  # Avoid mapping >256 MiB weight tensors through non-ReBAR BAR0 over Thunderbolt 5.
  GGML_VK_DISABLE_HOST_VISIBLE_VIDMEM="${GGML_VK_DISABLE_HOST_VISIBLE_VIDMEM:-1}" \
    "${cmd[@]}"
}

case "$mode" in
  run)
    need_model; build_device_args
    launch llama-cli -m "$model" "${device_args[@]}" ${passthrough[@]+"${passthrough[@]}"}
    ;;
  serve)
    need_model; build_device_args
    launch llama-server -m "$model" "${device_args[@]}" ${passthrough[@]+"${passthrough[@]}"}
    ;;
  bench)
    need_model; build_device_args
    launch llama-bench -m "$model" "${device_args[@]}" ${passthrough[@]+"${passthrough[@]}"}
    ;;
  test-ops)
    if (( ${#passthrough[@]} )); then
      launch test-backend-ops test "${passthrough[@]}"
    else
      launch test-backend-ops test -o ADD
      launch test-backend-ops test -o MUL_MAT
      launch test-backend-sched-inputs
    fi
    ;;
esac
