#!/usr/bin/env bash
#
# recipes/gaming/run.sh — launch Windows games via CrossOver/Wine + DXVK/vkd3d-proton
# against MacRDNA's universal Mesa RADV Vulkan ICD through `macrdna exec vulkan`.
#
# Only <prefix>/apps/gaming/bin and <prefix>/bin/macrdna are used.

set -euo pipefail
# Homebrew tools are found for non-interactive shells, but append them so a
# user's virtualenv or custom toolchain earlier on PATH still wins.
export PATH="$PATH:${HOMEBREW_PREFIX:+$HOMEBREW_PREFIX/bin:}/opt/homebrew/bin:/usr/local/bin"

APP="gaming"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

usage() {
  cat <<EOF
Usage: run.sh [--prefix <dir>] [--dry-run] [--bottle <WINEPREFIX>] [--wine <path>]
              [--output <DP-1|auto>] [--mode <fullscreen|windowed>]
              [run] [--] <exe_or_wine_args...>
       run.sh [--prefix <dir>] bottle <list|status|enable|disable> [bottle] [options]

Launch a Windows Direct3D/Vulkan game on the AMD GPU through macrdna exec vulkan.
Defaults to Mac-screen zero-copy Metal WSI presentation; pass --output to scan out
directly on a monitor wired to the AMD GPU.

Modes:
  run                 launch the game; the default (macrdna app run gaming passes
                      it along)
  bottle              configure CrossOver bottles once so CrossOver.app and Steam
                      launched from the GUI use the AMD GPU (list, status, enable,
                      disable); see 'run.sh bottle --help'. --prefix, --dry-run,
                      --output and --mode given before it are forwarded; --bottle
                      and --wine do not apply to it (name the bottle after bottle).

Options:
  --prefix <dir>      MacRDNA SDK prefix (default: \$MACRDNA_HOME, else installed
                      prefix, else ~/.local/macrdna)
  --dry-run           print the command instead of running it
  --bottle <dir>      Wine prefix / CrossOver bottle path (sets WINEPREFIX)
  --wine <path>       Wine executable path (sets MACRDNA_WINE_BIN)
  --output <conn>     Direct GPU scanout connector (e.g. DP-1 or auto)
  --mode <mode>       Direct scanout mode: fullscreen or windowed
  -h, --help          show this help

Everything after the options, or after --, goes to Wine unchanged.
EOF
}

usage_error() { printf 'run.sh (%s): %s (see --help)\n' "$APP" "$*" >&2; exit 2; }
die() { printf 'run.sh (%s): error: %s\n' "$APP" "$*" >&2; exit 1; }

# Prefix: --prefix, then $MACRDNA_HOME, then the prefix this script is installed
# in (<prefix>/libexec/macrdna/recipes/gaming), then ~/.local/macrdna.
default_prefix() {
  if [[ -n "${MACRDNA_HOME:-}" ]]; then printf '%s\n' "$MACRDNA_HOME"; return; fi
  local installed=""
  if installed="$(cd "$SCRIPT_DIR/../../../.." 2>/dev/null && pwd)"; then
    if [[ -n "$installed" && -x "$installed/bin/macrdna" ]]; then printf '%s\n' "$installed"; return; fi
  fi
  printf '%s\n' "$HOME/.local/macrdna"
}

PREFIX=""
dry_run=0
mode_seen=0
bottle=""
wine_bin=""
wsi_args=()   # --output/--mode as `macrdna exec` flags
wsi_env=()    # the same settings as driver environment variables
while (( $# )); do
  case "$1" in
    --prefix)
      [[ $# -ge 2 && -n "$2" ]] || usage_error "--prefix needs a directory"
      PREFIX="$2"; shift 2 ;;
    --prefix=*) PREFIX="${1#--prefix=}"; shift ;;
    --dry-run) dry_run=1; shift ;;
    --bottle)
      [[ $# -ge 2 && -n "$2" ]] || usage_error "--bottle needs a directory"
      bottle="$2"
      case "$bottle" in /*) ;; *) bottle="$PWD/$bottle" ;; esac
      shift 2 ;;
    --wine)
      [[ $# -ge 2 && -n "$2" ]] || usage_error "--wine needs a path"
      wine_bin="$2"; shift 2 ;;
    --output)
      [[ $# -ge 2 && -n "$2" ]] || usage_error "--output needs a connector"
      wsi_args+=(--output "$2"); wsi_env+=("MLG_WSI_OUTPUT=$2"); shift 2 ;;
    --mode)
      [[ $# -ge 2 && -n "$2" ]] || usage_error "--mode needs fullscreen or windowed"
      case "$2" in
        fullscreen|windowed) ;;
        *) usage_error "--mode must be fullscreen or windowed (got: $2)" ;;
      esac
      wsi_args+=(--mode "$2"); wsi_env+=("MLG_WSI_MODE=$2"); shift 2 ;;
    bottle)
      # Per-bottle CrossOver setup: hand the remaining arguments to bottle.sh. A game
      # executable that is literally named bottle goes after `--`.
      shift
      bottle_args=()
      [[ -z "$bottle" ]] || usage_error "--bottle does not apply before 'bottle' (use: bottle <cmd> <bottle>)"
      [[ -z "$wine_bin" ]] || usage_error "--wine does not apply to bottle mode"
      [[ -z "$PREFIX" ]] || bottle_args+=(--prefix "$PREFIX")
      (( ! dry_run )) || bottle_args+=(--dry-run)
      exec "$SCRIPT_DIR/bottle.sh" ${bottle_args[@]+"${bottle_args[@]}"} ${wsi_args[@]+"${wsi_args[@]}"} "$@" ;;
    run)
      # `macrdna app run gaming` forwards the mode word ahead of the launch arguments.
      if (( ! mode_seen )); then mode_seen=1; shift; else break; fi ;;
    serve|bench)
      if (( ! mode_seen )); then usage_error "unsupported mode '$1' (the gaming recipe only provides: run, bottle)"; else break; fi ;;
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

# Settings this script adds to the launch environment (printed by --dry-run too).
env_args=()
[[ -z "$bottle" ]] || env_args+=("WINEPREFIX=$bottle")
[[ -z "$wine_bin" ]] || env_args+=("MACRDNA_WINE_BIN=$wine_bin")

# Only macrdna builds with direct scanout accept --output/--mode in `exec`; when the
# installed one does not advertise --output, hand the same settings to the driver
# through its environment instead. A prefix without a macrdna CLI cannot be probed, so
# a dry run against it shows the flag form.
if (( ${#wsi_args[@]} )) && [[ -x "$MACRDNA_BIN" ]]; then
  exec_help="$("$MACRDNA_BIN" exec --help 2>&1 || true)"
  if [[ "$exec_help" != *--output* ]]; then
    env_args+=("${wsi_env[@]}")
    wsi_args=()
  fi
fi

cmd=("$MACRDNA_BIN" exec vulkan ${wsi_args[@]+"${wsi_args[@]}"} -- "$LAUNCHER" "$@")
if (( dry_run )); then
  printf '%q ' ${env_args[@]+"${env_args[@]}"} "${cmd[@]}"
  printf '\n'
  exit 0
fi

[[ -x "$MACRDNA_BIN" ]] || die "macrdna CLI not found: $MACRDNA_BIN"
[[ -x "$LAUNCHER" ]] || die "gaming recipe not installed ($LAUNCHER). Run: macrdna app install $APP"
for setting in ${env_args[@]+"${env_args[@]}"}; do export "${setting?}"; done
exec "${cmd[@]}"
