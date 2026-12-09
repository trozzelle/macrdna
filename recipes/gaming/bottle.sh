#!/usr/bin/env bash
#
# recipes/gaming/bottle.sh — route CrossOver bottles through MacRDNA's Mesa RADV Vulkan ICD
# once, so CrossOver.app and Steam launches from the GUI run on the AMD GPU without a terminal.
#
# CrossOver's own `wine` ignores WINEPREFIX and discards WINEDLLOVERRIDES, so a GUI launch
# only sees what the bottle itself carries: the [EnvironmentVariables] section of its
# cxbottle.conf, the DLL overrides in its user.reg and the DLLs in its system32/syswow64.
# `enable` stages DXVK and vkd3d-proton into the bottle and writes those settings;
# `disable` puts every touched value and file back exactly as it was.
#
# Only <prefix>/apps/gaming, <prefix>/share/vulkan and the bottle itself are used.

set -euo pipefail
# Homebrew tools are found for non-interactive shells, but append them so a
# user's virtualenv or custom toolchain earlier on PATH still wins.
export PATH="$PATH:${HOMEBREW_PREFIX:+$HOMEBREW_PREFIX/bin:}/opt/homebrew/bin:/usr/local/bin"

APP="gaming"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TAB=$'\t'

STATE_NAME=".macrdna-gaming.state"
BACKUP_NAME=".macrdna-gaming.backup"
DEFAULT_BOTTLE_PATH="$HOME/Library/Application Support/CrossOver/Bottles"

# The cxbottle.conf [EnvironmentVariables] keys and the user.reg DLL overrides this script manages.
CONF_KEYS=(CX_GRAPHICS_BACKEND CX_LIBVULKAN VK_ICD_FILENAMES VK_DRIVER_FILES MACRDNA_SOCKET MLG_WSI_OUTPUT MLG_WSI_MODE DXVK_HUD)
REG_KEYS=(d3d8 d3d9 d3d10core d3d11 d3d12 d3d12core dxgi)

usage() {
  cat <<'EOF'
Usage: bottle.sh [--prefix <dir>] <command> [bottle] [options]

Configure CrossOver bottles once so CrossOver.app and Steam launched from the GUI use
the AMD GPU through MacRDNA's Mesa RADV Vulkan ICD, with no terminal involved.

Commands:
  list                list the CrossOver bottles found in CX_BOTTLE_PATH and whether
                      each one is enabled
  status [bottle]     show the AMD GPU settings of one bottle, or of every bottle
  enable <bottle>     stage DXVK and vkd3d-proton into the bottle and point it at the
                      RADV ICD and the Khronos Vulkan loader
  disable <bottle>    undo `enable`, restoring every value and DLL it replaced

<bottle> is a bottle name, looked up in CX_BOTTLE_PATH (default
~/Library/Application Support/CrossOver/Bottles), or a path to a bottle directory
(absolute, or relative and containing a slash, such as ./Steam).

Options:
  --prefix <dir>      MacRDNA SDK prefix (default: $MACRDNA_HOME, else installed
                      prefix, else ~/.local/macrdna)
  --output <conn>     enable: scan out directly on a monitor wired to the AMD GPU
                      (e.g. DP-1 or auto); sets MLG_WSI_OUTPUT. Omit it to present
                      on the Mac screen through the Metal WSI.
  --mode <mode>       enable: fullscreen or windowed; sets MLG_WSI_MODE
  --hud <spec>        enable: DXVK_HUD value, e.g. fps
  --socket <path>     enable: macrdnad socket (default: $MACRDNA_SOCKET, else
                      /tmp/macrdnad.sock)
  --dry-run           enable/disable: print the planned changes and modify nothing
  --force             enable/disable: proceed even when a running wineserver holds
                      the bottle
  -h, --help          show this help

`enable` can be repeated: it changes the optional settings (--output, --mode, --hud)
to match the new flags and never overwrites the original backups. Quit CrossOver and
every Windows program in the bottle before running enable or disable.
EOF
}

usage_error() { printf 'bottle.sh (%s): %s (see --help)\n' "$APP" "$*" >&2; exit 2; }
die() { printf 'bottle.sh (%s): error: %s\n' "$APP" "$*" >&2; exit 1; }
warn() { printf 'bottle.sh (%s): warning: %s\n' "$APP" "$*" >&2; }
note() { printf '%s\n' "$*"; }

# Prefix: --prefix, then $MACRDNA_HOME, then the prefix this script is installed
# in (<prefix>/libexec/macrdna/recipes/gaming), then ~/.local/macrdna.
default_prefix() {
  if [[ -n "${MACRDNA_HOME:-}" ]]; then printf '%s\n' "$MACRDNA_HOME"; return; fi
  local installed
  installed="$(cd "$SCRIPT_DIR/../../../.." 2>/dev/null && pwd || true)"
  if [[ -n "$installed" && -x "$installed/bin/macrdna" ]]; then printf '%s\n' "$installed"; return; fi
  printf '%s\n' "$HOME/.local/macrdna"
}

# --- registry and cxbottle.conf editing -------------------------------------------------------
# One perl helper edits both files line by line and writes them back through a temporary
# file in the same directory, so every comment, section and unrelated key survives and a
# failure never leaves a half-written file.
#   get      <conf|reg> <file> <key>...        print "key<TAB>value" for each key that is set
#   snapshot <conf|reg> <file> <key>...        print the state lines that record the current values
#   apply    <conf|reg> <file> <KEY=VAL|-KEY>... set or remove keys
#   restore  <conf|reg> <file> <state-file>    put back what snapshot recorded
read -r -d '' PERL_SRC <<'PERL_EOF' || true
use strict;
use warnings;

my ($op, $kind, $file, @args) = @ARGV;
my %kinds = (
  conf => {
    hdr    => qr/^\[EnvironmentVariables\]\s*$/,
    create => sub { return ('[EnvironmentVariables]') },
    key    => sub { my $k = quotemeta $_[0]; return qr/^\s*"$k"\s*=/ },
    line   => sub { return qq{"$_[0]" = "$_[1]"} },
  },
  reg => {
    hdr    => qr/^\[Software\\\\Wine\\\\DllOverrides\](?:\s+\d+)?\s*$/,
    create => sub {
      my $now = time;
      my $ft  = sprintf '%x', ($now + 11644473600) * 10000000;
      return ("[Software\\\\Wine\\\\DllOverrides] $now", "#time=$ft");
    },
    key    => sub { my $k = quotemeta $_[0]; return qr/^"$k"=/i },
    line   => sub { return qq{"$_[0]"="$_[1]"} },
  },
);
my $K = $kinds{$kind} or die "unknown kind: $kind\n";

my $exists = -e $file;
my $orig = '';
if ($exists) {
  open my $in, '<:raw', $file or die "cannot read $file: $!\n";
  $orig = do { local $/; <$in> };
  close $in;
}
my @lines = split /\n/, $orig, -1;
pop @lines if @lines && $lines[-1] eq '';

sub blank { return $_[0] !~ /\S/ }

# (start, end): header index and the index just past the section's last line.
sub find_section {
  for my $i (0 .. $#lines) {
    next unless $lines[$i] =~ $K->{hdr};
    my $j = $i + 1;
    $j++ while $j <= $#lines && $lines[$j] !~ /^\[/;
    return ($i, $j);
  }
  return;
}

sub value_of {
  my ($line) = @_;
  $line =~ /=\s*(.*?)\s*$/ or return '';
  my $v = $1;
  $v =~ s/^"(.*)"$/$1/;
  return $v;
}

sub first_match {
  my ($s, $e, $key) = @_;
  my $re = $K->{key}->($key);
  for my $i ($s + 1 .. $e - 1) { return $i if $lines[$i] =~ $re }
  return;
}

# edits: [key, full line or undef to remove, optional position]. A line that is not in the
# section yet goes back at its recorded position, else after the section's last non-blank line.
sub edit_section {
  my @edits = @_;
  my ($s, $e) = find_section();
  if (!defined $s) {
    my @add = grep { defined $_->[1] } @edits;
    return unless @add;
    push @lines, '' if @lines && !blank($lines[-1]);
    push @lines, $K->{create}->(), map { $_->[1] } @add;
    return;
  }
  my @sec = @lines[$s + 1 .. $e - 1];
  my @pending;
  for my $edit (@edits) {
    my ($key, $text, $pos) = @$edit;
    my $re = $K->{key}->($key);
    my $found = 0;
    my @keep;
    for my $l (@sec) {
      if ($l =~ $re) {
        if (defined $text && !$found) { push @keep, $text }
        $found = 1;
        next;
      }
      push @keep, $l;
    }
    @sec = @keep;
    push @pending, [$text, $pos] if defined $text && !$found;
  }
  for my $p (sort { (defined $a->[1] ? $a->[1] : 1e9) <=> (defined $b->[1] ? $b->[1] : 1e9) } @pending) {
    my $at;
    if (defined $p->[1]) { $at = $p->[1] < @sec ? $p->[1] : scalar @sec }
    else {
      $at = 0;
      for my $i (0 .. $#sec) { $at = $i + 1 unless blank($sec[$i]) }
    }
    splice @sec, $at, 0, $p->[0];
  }
  splice @lines, $s + 1, $e - $s - 1, @sec;
}

sub write_back {
  my $new = @lines ? join("\n", @lines) . "\n" : '';
  return if $new eq $orig;
  my $tmp  = "$file.tmp.$$";
  my $mode = $exists ? ((stat $file)[2] & 07777) : 0644;
  open my $out, '>:raw', $tmp or die "cannot write $tmp: $!\n";
  print {$out} $new or die "write failed: $!\n";
  close $out or die "write failed: $!\n";
  chmod $mode, $tmp;
  rename $tmp, $file or do { unlink $tmp; die "cannot replace $file: $!\n" };
}

if ($op eq 'get') {
  my ($s, $e) = find_section();
  exit 0 unless defined $s;
  for my $key (@args) {
    my $i = first_match($s, $e, $key);
    print "$key\t", value_of($lines[$i]), "\n" if defined $i;
  }
} elsif ($op eq 'snapshot') {
  my ($s, $e) = find_section();
  my $lead = (@lines && !blank($lines[-1])) ? 1 : 0;
  print "$kind-section\t", (defined $s ? 'present' : 'created'), "\t$lead\n";
  for my $key (@args) {
    my $i = defined $s ? first_match($s, $e, $key) : undef;
    print "$kind\t$key\t", (defined $i ? ($i - $s - 1) . "\t$lines[$i]" : '<absent>'), "\n";
  }
} elsif ($op eq 'apply') {
  my @edits;
  for my $a (@args) {
    if ($a =~ /^-(.+)$/s) { push @edits, [$1, undef] }
    elsif ($a =~ /^([^=]+)=(.*)$/s) { push @edits, [$1, $K->{line}->($1, $2)] }
    else { die "bad edit: $a\n" }
  }
  edit_section(@edits);
  write_back();
} elsif ($op eq 'restore') {
  open my $st, '<', $args[0] or die "cannot read $args[0]: $!\n";
  my (@edits, $created, $lead);
  while (my $l = <$st>) {
    chomp $l;
    my ($k, $a, $b, $c) = split /\t/, $l, 4;
    next unless defined $k;
    if ($k eq "$kind-section") { $created = $a eq 'created'; $lead = $b }
    elsif ($k eq $kind) { push @edits, ($b eq '<absent>' ? [$a, undef] : [$a, $c, $b]) }
  }
  close $st;
  edit_section(@edits);
  if ($created) {
    my ($s, $e) = find_section();
    if (defined $s) {
      my $empty = 1;
      for my $i ($s + 1 .. $e - 1) {
        next if blank($lines[$i]) || $lines[$i] =~ /^#time=/;
        $empty = 0;
      }
      if ($empty) {
        splice @lines, $s, $e - $s;
        splice @lines, $s - 1, 1 if $lead && $s > 0 && blank($lines[$s - 1]);
      }
    }
  }
  write_back();
} else {
  die "unknown operation: $op\n";
}
PERL_EOF

PERL_BIN="/usr/bin/perl"
[[ -x "$PERL_BIN" ]] || PERL_BIN="$(command -v perl || true)"

edit_tool() { "$PERL_BIN" -e "$PERL_SRC" -- "$@"; }

# --- bottle lookup ----------------------------------------------------------------------------
# bottle_dirs: every non-empty CX_BOTTLE_PATH directory, one per line (CrossOver's own lookup
# order; empty segments such as a leading or doubled colon are ignored).
bottle_dirs() {
  local rest dir
  rest="${CX_BOTTLE_PATH:-$DEFAULT_BOTTLE_PATH}:"
  while [[ -n "$rest" ]]; do
    dir="${rest%%:*}"; rest="${rest#*:}"
    [[ -n "$dir" ]] || continue
    printf '%s\n' "$dir"
  done
}

is_bottle() { [[ -f "$1/cxbottle.conf" && -f "$1/system.reg" ]]; }

# resolve_bottle <name-or-path>: sets BOTTLE to the canonical directory of an existing bottle.
resolve_bottle() {
  local arg="$1" dir candidate=""
  case "$arg" in
    */*|.|..)
      case "$arg" in /*) candidate="$arg" ;; *) candidate="$PWD/$arg" ;; esac ;;
    *)
      while IFS= read -r dir; do
        if is_bottle "$dir/$arg"; then candidate="$dir/$arg"; break; fi
      done < <(bottle_dirs)
      if [[ -z "$candidate" ]] && is_bottle "$PWD/$arg"; then candidate="$PWD/$arg"; fi
      if [[ -z "$candidate" ]]; then
        local searched=""
        while IFS= read -r dir; do searched="$searched
  $dir"; done < <(bottle_dirs)
        die "no CrossOver bottle named '$arg' in CX_BOTTLE_PATH:$searched
Pass a bottle path (./$arg) or run '$(basename "$0") list' to see the bottles."
      fi ;;
  esac
  [[ -d "$candidate" ]] || die "bottle directory not found: $candidate"
  is_bottle "$candidate" || die "not a CrossOver bottle (cxbottle.conf or system.reg is missing): $candidate"
  BOTTLE="$(cd "$candidate" && pwd -P)"
  STATE="$BOTTLE/$STATE_NAME"
  BACKUP="$BOTTLE/$BACKUP_NAME"
}

# --- live wineserver detection ----------------------------------------------------------------
# A wineserver that serves the bottle either holds system.reg/user.reg open or runs with the
# bottle as its working directory. Without lsof nothing can be detected.
wineserver_pids() {
  command -v lsof >/dev/null 2>&1 || return 0
  {
    lsof -F pcn -- "$BOTTLE/system.reg" "$BOTTLE/user.reg" 2>/dev/null || true
    lsof -a -c wineserver -d cwd -F pcn 2>/dev/null || true
  } | awk -v b="$BOTTLE" '
    /^p/ { pid = substr($0, 2); cmd = "" }
    /^c/ { cmd = substr($0, 2) }
    /^n/ {
      name = substr($0, 2)
      if (cmd ~ /^wine/ && (name == b || name == b "/system.reg" || name == b "/user.reg") && !(pid in seen)) {
        seen[pid] = 1; print pid
      }
    }'
}

# check_wineserver <force> <dry-run>
check_wineserver() {
  local force="$1" dry="$2" pids
  pids="$(wineserver_pids | tr '\n' ' ')"
  pids="${pids% }"
  [[ -n "$pids" ]] || return 0
  if (( dry )); then
    warn "a running wineserver (pid $pids) holds this bottle; quit CrossOver and its programs before running without --dry-run"
  elif (( force )); then
    warn "a running wineserver (pid $pids) holds this bottle; continuing because of --force"
  else
    die "a running wineserver (pid $pids) holds the bottle $BOTTLE.
Quit CrossOver and every program in the bottle first, or pass --force to override."
  fi
}

# --- Vulkan loader discovery ------------------------------------------------------------------
# find_x86_64_loader: sets LOADER to the first x86_64-capable Khronos libvulkan.1.dylib.
find_x86_64_loader() {
  local cand archs
  local -a cands
  LOADER=""
  cands=("$PREFIX/apps/$APP/lib/libvulkan.1.dylib" "$PREFIX/lib/libvulkan.1.dylib")
  [[ -z "${VULKAN_SDK:-}" ]] || cands+=("$VULKAN_SDK/lib/libvulkan.1.dylib")
  cands+=(/usr/local/lib/libvulkan.1.dylib /opt/homebrew/lib/libvulkan.1.dylib)
  for cand in "${cands[@]}"; do
    [[ -f "$cand" ]] || continue
    if command -v lipo >/dev/null 2>&1; then
      archs="$(lipo -archs "$cand" 2>/dev/null || true)"
      case " $archs " in *" x86_64 "*) ;; *) continue ;; esac
    fi
    LOADER="$cand"; return 0
  done
  return 1
}

# --- DLL plan ---------------------------------------------------------------------------------
# dll_plan: one "<source file><TAB><system32|syswow64>" line per DLL to stage.
dll_plan() {
  local root="$PREFIX/apps/$APP/dlls" spec dir sub f
  for spec in dxvk/x64:system32 vkd3d-proton/x64:system32 dxvk/x32:syswow64 vkd3d-proton/x86:syswow64; do
    dir="$root/${spec%%:*}"; sub="${spec##*:}"
    for f in "$dir"/*.dll; do
      [[ -f "$f" ]] || continue
      printf '%s\t%s\n' "$f" "$sub"
    done
  done
}

state_has_dll() { grep -qF -- "dll$TAB$1$TAB$2$TAB" "$STATE" 2>/dev/null; }

# value_of_conf <key>: the bottle's current setting, or empty.
conf_value() { edit_tool get conf "$BOTTLE/cxbottle.conf" "$1" | awk -F'\t' '{ sub(/^[^\t]*\t/, ""); print; exit }'; }

# --- argument parsing -------------------------------------------------------------------------
PREFIX=""
output=""
mode=""
hud=""
socket=""
dry_run=0
force=0
positional=()
while (( $# )); do
  case "$1" in
    --prefix)
      [[ $# -ge 2 && -n "$2" ]] || usage_error "--prefix needs a directory"
      PREFIX="$2"; shift 2 ;;
    --prefix=*) PREFIX="${1#--prefix=}"; shift ;;
    --output)
      [[ $# -ge 2 && -n "$2" ]] || usage_error "--output needs a connector"
      output="$2"; shift 2 ;;
    --mode)
      [[ $# -ge 2 && -n "$2" ]] || usage_error "--mode needs fullscreen or windowed"
      case "$2" in
        fullscreen|windowed) ;;
        *) usage_error "--mode must be fullscreen or windowed (got: $2)" ;;
      esac
      mode="$2"; shift 2 ;;
    --hud)
      [[ $# -ge 2 && -n "$2" ]] || usage_error "--hud needs a DXVK_HUD value"
      hud="$2"; shift 2 ;;
    --socket)
      [[ $# -ge 2 && -n "$2" ]] || usage_error "--socket needs a path"
      socket="$2"; shift 2 ;;
    --dry-run) dry_run=1; shift ;;
    --force) force=1; shift ;;
    -h|--help) usage; exit 0 ;;
    --) shift; while (( $# )); do positional+=("$1"); shift; done ;;
    -*) usage_error "unknown option: $1" ;;
    *) positional+=("$1"); shift ;;
  esac
done

(( ${#positional[@]} > 0 )) || usage_error "missing command (list, status, enable or disable)"
command_name="${positional[0]}"
bottle_arg="${positional[1]:-}"
(( ${#positional[@]} <= 2 )) || usage_error "unexpected argument: ${positional[2]}"

case "$command_name" in
  list|status|enable|disable) ;;
  *) usage_error "unknown command: $command_name" ;;
esac
if [[ "$command_name" != enable ]]; then
  [[ -z "$output$mode$hud$socket" ]] || usage_error "--output, --mode, --hud and --socket only apply to enable"
fi
case "$command_name" in
  list) [[ -z "$bottle_arg" ]] || usage_error "list takes no bottle" ;;
  enable|disable) [[ -n "$bottle_arg" ]] || usage_error "$command_name needs a bottle name or path" ;;
esac
(( ! force )) || [[ "$command_name" == enable || "$command_name" == disable ]] || usage_error "--force only applies to enable and disable"

[[ -n "$PREFIX" ]] || PREFIX="$(default_prefix)"
case "$PREFIX" in /*) ;; *) PREFIX="$PWD/$PREFIX" ;; esac
PREFIX="${PREFIX%/}"

[[ -x "$PERL_BIN" ]] || die "perl is required to edit cxbottle.conf and user.reg"

# --- list / status ----------------------------------------------------------------------------
# each_bottle <callback>: call the callback with every bottle directory found in CX_BOTTLE_PATH.
BOTTLES_FOUND=0
each_bottle() {
  local callback="$1" dir bottle
  BOTTLES_FOUND=0
  while IFS= read -r dir; do
    [[ -d "$dir" ]] || continue
    for bottle in "$dir"/*/; do
      bottle="${bottle%/}"
      is_bottle "$bottle" || continue
      BOTTLES_FOUND=$((BOTTLES_FOUND + 1))
      "$callback" "$bottle"
    done
  done < <(bottle_dirs)
}

enabled_label() { if [[ -f "$1/$STATE_NAME" ]]; then printf 'enabled'; else printf 'disabled'; fi; }

list_one() { printf '%-28s %-9s %s\n' "$(basename "$1")" "$(enabled_label "$1")" "$1"; }

cmd_list() {
  printf '%-28s %-9s %s\n' BOTTLE R9700 PATH
  each_bottle list_one
  (( BOTTLES_FOUND > 0 )) || note "(no CrossOver bottles found in CX_BOTTLE_PATH: $(bottle_dirs | tr '\n' ':' | sed 's/:$//'))"
}

# staged_count <relative source dir> <system32|syswow64>: "<identical>/<total>" DLLs of the prefix
# that the bottle holds unchanged.
staged_count() {
  local src="$PREFIX/apps/$APP/dlls/$1" sub="$2" f total=0 same=0
  for f in "$src"/*.dll; do
    [[ -f "$f" ]] || continue
    total=$((total + 1))
    if cmp -s "$f" "$BOTTLE/drive_c/windows/$sub/${f##*/}"; then same=$((same + 1)); fi
  done
  if (( total == 0 )); then printf 'n/a'; else printf '%d/%d' "$same" "$total"; fi
}

status_one() {
  BOTTLE="$1"
  STATE="$BOTTLE/$STATE_NAME"
  local key val reg_have=0 reg_missing="" reg_out
  printf 'Bottle:  %s\n' "$(basename "$BOTTLE")"
  printf 'Path:    %s\n' "$BOTTLE"
  printf 'R9700:   %s\n' "$(enabled_label "$BOTTLE")"
  for key in "${CONF_KEYS[@]}"; do
    val="$(conf_value "$key")"
    printf '  %-20s %s\n' "$key" "${val:-<unset>}"
  done
  reg_out="$(edit_tool get reg "$BOTTLE/user.reg" "${REG_KEYS[@]}")"
  for key in "${REG_KEYS[@]}"; do
    val="$(printf '%s\n' "$reg_out" | awk -F'\t' -v k="$key" '$1 == k { print $2 }')"
    if [[ "$val" == "native,builtin" ]]; then reg_have=$((reg_have + 1)); else reg_missing="$reg_missing $key"; fi
  done
  if [[ -z "$reg_missing" ]]; then
    printf '  %-20s %s\n' "DllOverrides" "7/7 native,builtin"
  else
    printf '  %-20s %d/7 native,builtin (not set:%s)\n' "DllOverrides" "$reg_have" "$reg_missing"
  fi
  printf '  %-20s system32 %s, syswow64 %s\n' "DXVK DLLs" "$(staged_count dxvk/x64 system32)" "$(staged_count dxvk/x32 syswow64)"
  printf '  %-20s system32 %s, syswow64 %s\n' "vkd3d-proton DLLs" "$(staged_count vkd3d-proton/x64 system32)" "$(staged_count vkd3d-proton/x86 syswow64)"
}

cmd_status() {
  if [[ -n "$bottle_arg" ]]; then
    resolve_bottle "$bottle_arg"
    status_one "$BOTTLE"
    return
  fi
  local first=1
  status_all_one() { if (( first )); then first=0; else printf '\n'; fi; status_one "$1"; }
  each_bottle status_all_one
  (( BOTTLES_FOUND > 0 )) || note "no CrossOver bottles found in CX_BOTTLE_PATH: $(bottle_dirs | tr '\n' ':' | sed 's/:$//')"
}

# --- enable -----------------------------------------------------------------------------------
cmd_enable() {
  resolve_bottle "$bottle_arg"
  local icd="$PREFIX/share/vulkan/icd.d/radeon_icd.json"
  local dxvk_probe="$PREFIX/apps/$APP/dlls/dxvk/x64/d3d11.dll"
  local vkd3d_probe="$PREFIX/apps/$APP/dlls/vkd3d-proton/x64/d3d12.dll"
  [[ -f "$icd" ]] || die "RADV ICD not found: $icd
Stage the universal RADV runtime into the prefix first (see recipes/gaming/README.md)."
  [[ -f "$dxvk_probe" ]] || die "DXVK DLLs not installed ($dxvk_probe). Run: macrdna app install $APP"
  [[ -f "$vkd3d_probe" ]] || die "vkd3d-proton DLLs not installed ($vkd3d_probe). Run: macrdna app install $APP"
  [[ -d "$BOTTLE/drive_c/windows/system32" ]] || die "not a prepared CrossOver bottle (drive_c/windows/system32 is missing): $BOTTLE"

  local libvulkan="${CX_LIBVULKAN:-}"
  if [[ -z "$libvulkan" ]]; then
    find_x86_64_loader || die "no x86_64 Khronos libvulkan.1.dylib found (looked in $PREFIX/apps/$APP/lib, $PREFIX/lib, \$VULKAN_SDK/lib, /usr/local/lib, /opt/homebrew/lib).
CrossOver would fall back to MoltenVK. Run: macrdna app install $APP
(or set CX_LIBVULKAN to an x86_64 libvulkan.1.dylib)"
    libvulkan="$LOADER"
  elif [[ ! -f "$libvulkan" ]]; then
    warn "CX_LIBVULKAN does not exist: $libvulkan"
  fi
  [[ -n "$socket" ]] || socket="${MACRDNA_SOCKET:-/tmp/macrdnad.sock}"

  local value
  for value in "$libvulkan" "$socket" "$output" "$hud" "$PREFIX"; do
    case "$value" in
      *\"*|*\\*|*$'\n'*) die "refusing a value with a quote, backslash or newline: $value" ;;
    esac
  done

  # The settings written to cxbottle.conf: KEY=VALUE sets, -KEY removes an optional key.
  local -a conf_edits
  conf_edits=("CX_GRAPHICS_BACKEND=wined3d" "CX_LIBVULKAN=$libvulkan"
    "VK_ICD_FILENAMES=$icd" "VK_DRIVER_FILES=$icd" "MACRDNA_SOCKET=$socket")
  if [[ -n "$output" ]]; then conf_edits+=("MLG_WSI_OUTPUT=$output"); else conf_edits+=("-MLG_WSI_OUTPUT"); fi
  if [[ -n "$mode" ]]; then conf_edits+=("MLG_WSI_MODE=$mode"); else conf_edits+=("-MLG_WSI_MODE"); fi
  if [[ -n "$hud" ]]; then conf_edits+=("DXVK_HUD=$hud"); else conf_edits+=("-DXVK_HUD"); fi
  local -a reg_edits
  reg_edits=()
  local key
  for key in "${REG_KEYS[@]}"; do reg_edits+=("$key=native,builtin"); done

  local plan
  plan="$(dll_plan)"

  if (( dry_run )); then
    check_wineserver "$force" 1
    note "Would enable the R9700 for the CrossOver bottle $BOTTLE"
    if [[ -f "$STATE" ]]; then note "  (already enabled: original backups are kept, settings are updated)"; fi
    note "cxbottle.conf [EnvironmentVariables]:"
    local edit
    for edit in ${conf_edits[@]+"${conf_edits[@]}"}; do
      case "$edit" in
        -*) note "  remove ${edit#-}" ;;
        *) note "  \"${edit%%=*}\" = \"${edit#*=}\"" ;;
      esac
    done
    note "user.reg [Software\\\\Wine\\\\DllOverrides]:"
    for edit in ${reg_edits[@]+"${reg_edits[@]}"}; do note "  \"${edit%%=*}\" = \"native,builtin\""; done
    note "DLLs:"
    local src sub dest
    while IFS="$TAB" read -r src sub; do
      [[ -n "$src" ]] || continue
      dest="$BOTTLE/drive_c/windows/$sub/${src##*/}"
      if [[ ! -d "$BOTTLE/drive_c/windows/$sub" ]]; then
        note "  skip ${src##*/} (no $sub in the bottle)"
      elif state_has_dll "$sub" "${src##*/}"; then
        note "  update ${src##*/} -> $sub (original already backed up)"
      elif [[ -e "$dest" || -L "$dest" ]]; then
        note "  replace ${src##*/} in $sub (original saved to $BACKUP_NAME/$sub)"
      else
        note "  add ${src##*/} to $sub"
      fi
    done <<EOF
$plan
EOF
    note "State: $STATE"
    return 0
  fi

  check_wineserver "$force" 0

  # First enable: record every value and file about to change before touching anything.
  if [[ ! -f "$STATE" ]]; then
    local tmp_state="$STATE.tmp.$$"
    {
      printf 'macrdna-gaming-bottle-state 1\n'
      edit_tool snapshot conf "$BOTTLE/cxbottle.conf" "${CONF_KEYS[@]}"
      edit_tool snapshot reg "$BOTTLE/user.reg" "${REG_KEYS[@]}"
    } > "$tmp_state" || { rm -f "$tmp_state"; die "could not read the bottle's settings"; }
    mv -f "$tmp_state" "$STATE"
  fi

  local src sub name dest
  while IFS="$TAB" read -r src sub; do
    [[ -n "$src" ]] || continue
    name="${src##*/}"
    if [[ ! -d "$BOTTLE/drive_c/windows/$sub" ]]; then
      note "skip $name (no $sub in the bottle)"
      continue
    fi
    dest="$BOTTLE/drive_c/windows/$sub/$name"
    if ! state_has_dll "$sub" "$name"; then
      if [[ -e "$dest" || -L "$dest" ]]; then
        mkdir -p "$BACKUP/$sub"
        cp -p "$dest" "$BACKUP/$sub/$name"
        printf 'dll\t%s\t%s\tpre\n' "$sub" "$name" >> "$STATE"
      else
        printf 'dll\t%s\t%s\tnew\n' "$sub" "$name" >> "$STATE"
      fi
    fi
    if ! cmp -s "$src" "$dest"; then
      cp -f "$src" "$dest.macrdna-tmp"
      mv -f "$dest.macrdna-tmp" "$dest"
    fi
  done <<EOF
$plan
EOF

  edit_tool apply conf "$BOTTLE/cxbottle.conf" "${conf_edits[@]}"
  edit_tool apply reg "$BOTTLE/user.reg" "${reg_edits[@]}"

  note "Enabled the R9700 for the CrossOver bottle $BOTTLE"
  note "  Vulkan loader: $libvulkan"
  note "  ICD:           $icd"
  if [[ -n "$output" ]]; then
    note "  Presenting:    directly on $output (${mode:-default mode})"
  else
    note "  Presenting:    on the Mac screen through the Metal WSI"
  fi
  note "Launch the bottle from CrossOver.app or Steam as usual. Undo with: bottle.sh disable $bottle_arg"
}

# --- disable ----------------------------------------------------------------------------------
cmd_disable() {
  resolve_bottle "$bottle_arg"
  [[ -f "$STATE" ]] || die "the R9700 is not enabled for this bottle (no $STATE_NAME): $BOTTLE"
  check_wineserver "$force" "$dry_run"

  local kind sub name flag
  if (( dry_run )); then
    note "Would disable the R9700 for the CrossOver bottle $BOTTLE"
    note "  restore the managed keys in cxbottle.conf and the DLL overrides in user.reg"
    while IFS="$TAB" read -r kind sub name flag; do
      [[ "$kind" == dll ]] || continue
      if [[ "$flag" == pre ]]; then
        note "  restore $name in $sub from $BACKUP_NAME/$sub"
      else
        note "  remove $name from $sub"
      fi
    done < "$STATE"
    note "  remove $STATE and $BACKUP"
    return 0
  fi

  edit_tool restore conf "$BOTTLE/cxbottle.conf" "$STATE"
  edit_tool restore reg "$BOTTLE/user.reg" "$STATE"
  while IFS="$TAB" read -r kind sub name flag; do
    [[ "$kind" == dll ]] || continue
    if [[ "$flag" == pre ]]; then
      if [[ -e "$BACKUP/$sub/$name" || -L "$BACKUP/$sub/$name" ]]; then
        cp -p "$BACKUP/$sub/$name" "$BOTTLE/drive_c/windows/$sub/$name.macrdna-tmp"
        mv -f "$BOTTLE/drive_c/windows/$sub/$name.macrdna-tmp" "$BOTTLE/drive_c/windows/$sub/$name"
      else
        warn "the backup of $sub/$name is missing; leaving the current file"
      fi
    else
      rm -f "$BOTTLE/drive_c/windows/$sub/$name"
    fi
  done < "$STATE"
  rm -rf "$BACKUP"
  rm -f "$STATE"
  note "Disabled the R9700 for the CrossOver bottle $BOTTLE; its original settings and DLLs are restored"
}

case "$command_name" in
  list) cmd_list ;;
  status) cmd_status ;;
  enable) cmd_enable ;;
  disable) cmd_disable ;;
esac
