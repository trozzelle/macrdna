#!/usr/bin/env bash
#
# scripts/macrdna-service.sh — repo-local helper; `macrdna service` is the
# primary user-facing command. Renders packaging/macos/com.macrdna.macrdnad.plist.in
# and manages the macrdnad launchd LaunchAgent (com.macrdna.macrdnad).
#
# macrdnad is located, in order, from --macrdnad PATH, then
# $MACRDNA_HOME (or ~/.local/macrdna)/libexec/macrdna/macrdnad, then
# <repo>/build/macrdnad.

set -euo pipefail
shopt -u patsub_replacement 2>/dev/null || true
export PATH="$PATH:${HOMEBREW_PREFIX:+$HOMEBREW_PREFIX/bin:}/opt/homebrew/bin:/usr/local/bin"

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TEMPLATE="$ROOT/packaging/macos/com.macrdna.macrdnad.plist.in"
PREFIX="${MACRDNA_HOME:-$HOME/.local/macrdna}"
AGENTS_DIR="${MACRDNA_LAUNCH_AGENTS_DIR:-$HOME/Library/LaunchAgents}"
LOGS_DIR="$HOME/Library/Logs/macrdna"
UID_NUM="$(id -u)"

LABEL="com.macrdna.macrdnad"
PLIST="$AGENTS_DIR/$LABEL.plist"

SOCK="${MACRDNA_SOCKET:-/tmp/macrdnad.sock}"
SLABS="8"
MAX_SLABS="16"
SLAB_MIB="64"
SLABS_SET=0
MAX_SLABS_SET=0
SLAB_MIB_SET=0
GAMING=0
DISPLAY=0
DEVICE=""
POWER_LIMIT=""
NO_OVERDRIVE=0
MACRDNAD=""

usage() {
  cat <<EOT
Usage: $0 <command> [options]

Commands:
  install    Write the LaunchAgent plist and bootstrap macrdnad
  uninstall  Bootout and remove the LaunchAgent plist
  start      Start the installed LaunchAgent
  stop       Stop the installed LaunchAgent
  restart    Restart the installed LaunchAgent
  status     Show launchd state and macrdna-stat summary
  logs       Tail recent logs from $LOGS_DIR
  render     Print the rendered plist to stdout (no launchctl calls)

Install/render options:
  --macrdnad PATH       macrdnad binary (default: installed prefix, then build/macrdnad)
  --socket PATH         macrdnad Unix socket (default: $SOCK)
  --gaming              Use the macrdnad gaming DART preset (explicit slab flags override it)
  --display             Enable the macrdnad display engine (direct scanout)
  --slabs N             Initial DART slabs (default: $SLABS)
  --max-slabs M         Max dynamic DART slabs (default: $MAX_SLABS)
  --slab-mib S          Slab size in MiB (default: $SLAB_MIB)
  --device SEL          GPU selector: auto | index:N | pci:1002:XXXX
  --power-limit WATTS   Boot-time power cap override (not persisted)
  --no-overdrive        Do not enable SMU OverDrive fan/acoustic control

Environment:
  MACRDNA_HOME                Installed prefix (default: ~/.local/macrdna)
  MACRDNA_LAUNCH_AGENTS_DIR   LaunchAgents directory (default: ~/Library/LaunchAgents)
  MACRDNA_TINYGPU_APP         Forwarded to macrdnad when set
  MACRDNA_FW_DIR              Forwarded to macrdnad when set
EOT
}

die() { printf 'macrdna-service: error: %s\n' "$*" >&2; exit 1; }

require_arg() {
  [[ "$2" -ge 2 ]] || die "$1 requires a value"
}

xml_escape() {
  local s="$1"
  s="${s//&/&amp;}"
  s="${s//</&lt;}"
  s="${s//>/&gt;}"
  printf '%s' "$s"
}

resolve_macrdnad() {
  if [[ -n "$MACRDNAD" ]]; then
    :
  elif [[ -x "$PREFIX/libexec/macrdna/macrdnad" ]]; then
    MACRDNAD="$PREFIX/libexec/macrdna/macrdnad"
  elif [[ -x "$ROOT/build/macrdnad" ]]; then
    MACRDNAD="$ROOT/build/macrdnad"
  else
    die "macrdnad not found (install the SDK prefix, run 'make macrdnad', or pass --macrdnad PATH)"
  fi
  [[ -x "$MACRDNAD" ]] || die "macrdnad is not executable: $MACRDNAD"
}

# Render the plist template to stdout.
render_plist() {
  [[ -f "$TEMPLATE" ]] || die "missing template: $TEMPLATE"
  local args=("$MACRDNAD" --socket "$SOCK")
  # --gaming comes first so explicit slab flags override the gaming preset.
  (( GAMING == 0 )) || args+=(--gaming)
  (( GAMING != 0 && SLABS_SET == 0 )) || args+=(--slabs "$SLABS")
  (( GAMING != 0 && MAX_SLABS_SET == 0 )) || args+=(--max-slabs "$MAX_SLABS")
  (( GAMING != 0 && SLAB_MIB_SET == 0 )) || args+=(--slab-mib "$SLAB_MIB")
  (( DISPLAY == 0 )) || args+=(--display)
  [[ -z "$DEVICE" ]] || args+=(--device "$DEVICE")
  [[ -z "$POWER_LIMIT" ]] || args+=(--power-limit "$POWER_LIMIT")
  (( NO_OVERDRIVE == 0 )) || args+=(--no-overdrive)

  local program_arguments="" environment="" arg
  for arg in "${args[@]}"; do
    program_arguments+="$(printf '\t\t<string>%s</string>' "$(xml_escape "$arg")")"$'\n'
  done
  program_arguments="${program_arguments%$'\n'}"

  environment+="$(printf '\t\t<key>MACRDNA_HOME</key>\n\t\t<string>%s</string>' "$(xml_escape "$PREFIX")")"$'\n'
  environment+="$(printf '\t\t<key>MACRDNA_SOCKET</key>\n\t\t<string>%s</string>' "$(xml_escape "$SOCK")")"$'\n'
  local var
  for var in MACRDNA_TINYGPU_APP MACRDNA_FW_DIR MACRDNA_POWER_CONFIG MACRDNA_LOCK_PATH; do
    if [[ -n "${!var:-}" ]]; then
      environment+="$(printf '\t\t<key>%s</key>\n\t\t<string>%s</string>' "$var" "$(xml_escape "${!var}")")"$'\n'
    fi
  done
  environment="${environment%$'\n'}"

  local path_value="${HOMEBREW_PREFIX:+$HOMEBREW_PREFIX/bin:}/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin"
  local line
  while IFS= read -r line || [[ -n "$line" ]]; do
    case "$line" in
      '@PROGRAM_ARGUMENTS@') printf '%s\n' "$program_arguments" ;;
      '@ENVIRONMENT@')       printf '%s\n' "$environment" ;;
      *)
        line="${line//@PATH@/$(xml_escape "$path_value")}"
        line="${line//@WORKING_DIRECTORY@/$(xml_escape "$HOME")}"
        line="${line//@LOG_PATH@/$(xml_escape "$LOGS_DIR/macrdnad.log")}"
        printf '%s\n' "$line"
        ;;
    esac
  done <"$TEMPLATE"
}

bootout_label() {
  local i
  launchctl bootout "gui/$UID_NUM/$LABEL" 2>/dev/null || true
  if [[ -f "$PLIST" ]]; then
    launchctl bootout "gui/$UID_NUM" "$PLIST" 2>/dev/null || true
  fi
  for ((i = 0; i < 60; i++)); do
    if ! launchctl print "gui/$UID_NUM/$LABEL" >/dev/null 2>&1; then
      return 0
    fi
    sleep 0.5
  done
  echo "macrdna-service: warning: $LABEL still loaded after 30s" >&2
}

bootstrap_label() {
  [[ -f "$PLIST" ]] || die "$LABEL is not installed (run: $0 install)"
  bootout_label
  launchctl bootstrap "gui/$UID_NUM" "$PLIST"
}

cmd="${1:-}"
if [[ -z "$cmd" || "$cmd" == "-h" || "$cmd" == "--help" ]]; then
  usage
  exit 0
fi
shift

while [[ $# -gt 0 ]]; do
  case "$1" in
    --macrdnad)     require_arg "$1" $#; MACRDNAD="$2"; shift 2 ;;
    --socket)       require_arg "$1" $#; SOCK="$2"; shift 2 ;;
    --slabs)        require_arg "$1" $#; SLABS="$2"; SLABS_SET=1; shift 2 ;;
    --max-slabs)    require_arg "$1" $#; MAX_SLABS="$2"; MAX_SLABS_SET=1; shift 2 ;;
    --slab-mib)     require_arg "$1" $#; SLAB_MIB="$2"; SLAB_MIB_SET=1; shift 2 ;;
    --device)       require_arg "$1" $#; DEVICE="$2"; shift 2 ;;
    --power-limit)  require_arg "$1" $#; POWER_LIMIT="$2"; shift 2 ;;
    --no-overdrive) NO_OVERDRIVE=1; shift ;;
    --gaming)       GAMING=1; shift ;;
    --display)      DISPLAY=1; shift ;;
    -h|--help)      usage; exit 0 ;;
    *)              die "unknown option: $1" ;;
  esac
done

case "$cmd" in
  render)
    resolve_macrdnad
    render_plist
    ;;

  install)
    resolve_macrdnad
    mkdir -p "$AGENTS_DIR" "$LOGS_DIR"
    bootout_label
    render_plist >"$PLIST"
    echo "Wrote $PLIST"
    bootstrap_label
    ;;

  uninstall)
    bootout_label
    rm -f "$PLIST"
    echo "Removed $LABEL"
    ;;

  start)
    bootstrap_label
    echo "Started $LABEL"
    ;;

  stop)
    bootout_label
    echo "Stopped $LABEL"
    ;;

  restart)
    bootout_label
    sleep 1
    bootstrap_label
    echo "Restarted $LABEL"
    ;;

  status)
    echo "=== launchd service ==="
    if print_out="$(launchctl print "gui/$UID_NUM/$LABEL" 2>/dev/null)"; then
      pid="$(awk '/pid = / && !done {print $3; done=1}' <<<"$print_out")"
      state="$(awk '/state = / && !done {print $3; done=1}' <<<"$print_out")"
      printf '  %-24s state=%-10s pid=%s\n' "$LABEL" "${state:-unknown}" "${pid:--}"
    elif [[ -f "$PLIST" ]]; then
      printf '  %-24s installed (stopped)\n' "$LABEL"
    else
      printf '  %-24s not installed\n' "$LABEL"
    fi
    echo "=== macrdna-stat ==="
    stat_bin=""
    for cand in "$PREFIX/bin/macrdna-stat" "$ROOT/build/macrdna-stat"; do
      if [[ -x "$cand" ]]; then stat_bin="$cand"; break; fi
    done
    if [[ -n "$stat_bin" ]]; then
      "$stat_bin" --socket "$SOCK" || true
    else
      echo "  macrdna-stat not found"
    fi
    ;;

  logs)
    tail -n 40 "$LOGS_DIR"/*.log 2>/dev/null || echo "No logs in $LOGS_DIR yet"
    ;;

  *)
    usage
    exit 2
    ;;
esac
