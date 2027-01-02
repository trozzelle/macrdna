#!/usr/bin/env bash
#
# install.sh — one-command source installer for macrdna on Apple Silicon macOS.
#
# Checks and installs missing prerequisites (Xcode Command Line Tools, Homebrew
# formulas for the selected runtimes, and the unmodified Apple-signed
# TinyGPU.app), builds macrdna, and stages a relocatable SDK prefix.
#
# Default stack: macrdnad + Metal fabric + Mesa RADV Vulkan + native HIP 7 + native HSA.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ORIG_ARGS=("$@")

PREFIX="${MACRDNA_HOME:-$HOME/.local/macrdna}"
BIN_DIR="$HOME/.local/bin"
NO_SYMLINK=0
WITH_HIP=1
WITH_RADV=1
WITH_HSA=1
RADV_UNIVERSAL=0
NO_DEPS=0
DRY_RUN=0
STAGE_EXISTING=0
REGISTER=1

TINYGPU_PINNED_COMMIT="c0d024f9ff0e1dc8fdf217f255da7101d91e8323"
TINYGPU_ZIP_SHA256="0c47285e2232643210555cf30ce08289b9e55da261c300e0c82e8448a359a21f"
TINYGPU_ZIP_URL="${MACRDNA_TINYGPU_ZIP_URL:-https://github.com/tinygrad/tinygpu_releases/raw/${TINYGPU_PINNED_COMMIT}/TinyGPU.zip}"
TINYGPU_TEAM_ID="9YG3G8543N"
TINYGPU_APP="/Applications/TinyGPU.app"
if [[ -n "${MACRDNA_TINYGPU_APP:-}" ]]; then
  # Accept the bundle or its Contents/MacOS/TinyGPU executable (matches `macrdna doctor`).
  TINYGPU_APP="$MACRDNA_TINYGPU_APP"
  while [[ "$TINYGPU_APP" == */ && "$TINYGPU_APP" != "/" ]]; do TINYGPU_APP="${TINYGPU_APP%/}"; done
  TINYGPU_APP="${TINYGPU_APP%/Contents/MacOS/TinyGPU}"
  case "$TINYGPU_APP" in
    /|"") printf 'install.sh: error: MACRDNA_TINYGPU_APP does not name a TinyGPU.app\n' >&2; exit 1 ;;
  esac
fi

usage() {
  cat <<EOF
Usage: $0 [options]

Builds macrdna from source and stages a relocatable SDK prefix. The default
install is the core daemon (macrdnad), the Metal fabric (libmacrdna_metal),
Mesa RADV Vulkan, native HIP 7, and native HSA.

Options:
  --prefix PATH     Installation prefix (default: \$MACRDNA_HOME or ~/.local/macrdna)
  --bin-dir PATH    Directory for the 'macrdna' symlink (default: ~/.local/bin)
  --no-symlink      Do not create <bin-dir>/macrdna
  --no-hip          Skip the native HIP 7 runtime and ROCm sysroot
  --no-radv         Skip the Mesa RADV Vulkan ICD
  --no-hsa          Skip the native HSA runtime (libhsa-runtime64)
  --with-hip        Include HIP 7 (default)
  --with-radv       Include RADV Vulkan (default)
  --with-hsa        Include HSA runtime (default)
  --radv-universal  Build RADV as universal arm64 + x86_64 libraries (Rosetta 2, CrossOver, Wine)
  --no-deps         Skip automatic prerequisite installation (CLT, Homebrew, TinyGPU.app)
  --stage-existing  Stage already-built artifacts from build/ without rebuilding
  --no-register     Skip post-install 'macrdna sdk register' (Vulkan ICD & sdk.json)
  --dry-run         Print planned installation actions without modifying the system
  -h, --help        Show this help
EOF
}

step() { printf '\n==> %s\n' "$*"; }
die()  { printf 'install.sh: error: %s\n' "$*" >&2; exit 1; }

require_arg() {
  [[ "$2" -ge 2 ]] || die "$1 requires a value"
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --prefix)         require_arg "$1" $#; PREFIX="$2"; shift 2 ;;
    --bin-dir)        require_arg "$1" $#; BIN_DIR="$2"; shift 2 ;;
    --no-symlink)     NO_SYMLINK=1; shift ;;
    --no-hip)         WITH_HIP=0; shift ;;
    --with-hip)       WITH_HIP=1; shift ;;
    --no-radv)        WITH_RADV=0; shift ;;
    --with-radv)      WITH_RADV=1; shift ;;
    --no-hsa)         WITH_HSA=0; shift ;;
    --with-hsa)       WITH_HSA=1; shift ;;
    --radv-universal) RADV_UNIVERSAL=1; shift ;;
    --no-deps)        NO_DEPS=1; shift ;;
    --stage-existing) STAGE_EXISTING=1; shift ;;
    --no-register)    REGISTER=0; shift ;;
    --dry-run)        DRY_RUN=1; shift ;;
    -h|--help)        usage; exit 0 ;;
    *)                die "unknown option: $1" ;;
  esac
done

if (( RADV_UNIVERSAL && WITH_RADV == 0 )); then
  printf 'install.sh: error: --radv-universal needs the radv runtime (drop --no-radv)\n' >&2
  exit 2
fi

# Ensure Homebrew is on PATH if already installed.
if [[ -x "/opt/homebrew/bin/brew" ]]; then
  export PATH="/opt/homebrew/bin:/opt/homebrew/sbin:$PATH"
elif [[ -x "/usr/local/bin/brew" ]]; then
  export PATH="/usr/local/bin:/usr/local/sbin:$PATH"
fi

HOST_OS="$(uname -s)"
HOST_ARCH="$(uname -m)"
if [[ "$HOST_OS" != "Darwin" || "$HOST_ARCH" != "arm64" ]]; then
  if (( DRY_RUN == 0 )); then
    die "macrdna requires Apple Silicon macOS (Darwin arm64); detected ${HOST_OS} ${HOST_ARCH}"
  fi
fi

# Runtimes selected for this install (core is always built).
RUNTIMES=()
(( WITH_RADV )) && RUNTIMES+=("radv")
(( WITH_HIP ))  && RUNTIMES+=("hip")
(( WITH_HSA ))  && RUNTIMES+=("hsa")

# Homebrew formulas required by the selected runtimes.
BREW_FORMULAS=()
add_formula_unique() {
  local pkg="$1" cur
  for cur in "${BREW_FORMULAS[@]+"${BREW_FORMULAS[@]}"}"; do
    [[ "$cur" == "$pkg" ]] && return 0
  done
  BREW_FORMULAS+=("$pkg")
}
if (( WITH_HIP )); then
  for p in cmake ninja llvm@22 lld@22; do add_formula_unique "$p"; done
fi
if (( WITH_RADV )); then
  for p in meson ninja pkg-config glslang python; do add_formula_unique "$p"; done
fi

# Arguments forwarded to scripts/install-prefix.sh.
INSTALL_PREFIX_ARGS=(--prefix "$PREFIX" --bin-dir "$BIN_DIR")
(( NO_SYMLINK ))     && INSTALL_PREFIX_ARGS+=(--no-symlink)
(( WITH_HIP == 0 ))  && INSTALL_PREFIX_ARGS+=(--no-hip)
(( WITH_RADV == 0 )) && INSTALL_PREFIX_ARGS+=(--no-radv)
(( WITH_HSA == 0 ))  && INSTALL_PREFIX_ARGS+=(--no-hsa)
(( RADV_UNIVERSAL )) && INSTALL_PREFIX_ARGS+=(--radv-universal)
(( NO_DEPS ))        && INSTALL_PREFIX_ARGS+=(--no-deps)
(( STAGE_EXISTING )) && INSTALL_PREFIX_ARGS+=(--stage-existing)

# ---------------------------------------------------------------------------
# Dry-run summary
# ---------------------------------------------------------------------------
if (( DRY_RUN )); then
  step "macrdna installer dry-run plan"
  echo "  Host:       ${HOST_OS} ${HOST_ARCH}"
  echo "  Source:     ${SCRIPT_DIR}"
  echo "  Prefix:     ${PREFIX}"
  if (( NO_SYMLINK )); then
    echo "  Symlink:    disabled (--no-symlink)"
  else
    echo "  Symlink:    ${BIN_DIR}/macrdna -> ${PREFIX}/bin/macrdna"
  fi
  if (( REGISTER )); then
    echo "  Discovery:  ~/.config/macrdna/sdk.json + Vulkan ICD (macrdna sdk register)"
  else
    echo "  Discovery:  skipped (--no-register)"
  fi
  echo "  Core stack: macrdna CLI, macrdnad, macrdna-stat, macrdna-hipcc, libmlg_drm, libdrm_mlg, libmacrdna_metal"
  if [[ ${#RUNTIMES[@]} -gt 0 ]]; then
    echo "  Runtimes:   ${RUNTIMES[*]}"
  else
    echo "  Runtimes:   none"
  fi
  if (( RADV_UNIVERSAL )); then
    echo "  RADV:       universal arm64 + x86_64 (--radv-universal)"
  fi
  if (( NO_DEPS )); then
    echo "  Prereqs:    skipped (--no-deps)"
  else
    echo "  Prereqs:"
    echo "    1. Xcode Command Line Tools (clang, make, git)"
    if [[ ${#BREW_FORMULAS[@]} -gt 0 ]]; then
      echo "    2. Homebrew (official non-interactive installer if missing) + formulas: ${BREW_FORMULAS[*]}"
    else
      echo "    2. Homebrew formulas: none required"
    fi
    echo "    3. Stock Apple-signed TinyGPU.app (TeamIdentifier=${TINYGPU_TEAM_ID})"
    echo "       Pinned URL: ${TINYGPU_ZIP_URL}"
    echo "       Pinned SHA-256: ${TINYGPU_ZIP_SHA256}"
    echo "       Verify SHA-256 + codesign --verify --deep --strict + ditto into ${TINYGPU_APP}"
  fi
  echo "  Upstream:   third_party/mac_linuxgpu (fetched unmodified at its pinned commit if missing)"
  echo "  Stage cmd:  bash scripts/install-prefix.sh ${INSTALL_PREFIX_ARGS[*]}"
  exit 0
fi

# ---------------------------------------------------------------------------
# Prerequisite installation (unless --no-deps)
# ---------------------------------------------------------------------------
_TINYGPU_TMP_DIR=""
cleanup_tinygpu_tmp() {
  if [[ -n "$_TINYGPU_TMP_DIR" ]]; then
    rm -rf "$_TINYGPU_TMP_DIR"
    _TINYGPU_TMP_DIR=""
  fi
}

# Verify a TinyGPU.app bundle is Apple-signed by the pinned TeamIdentifier.
verify_tinygpu_signature() {
  local app="$1" sig_out
  /usr/bin/codesign --verify --deep --strict "$app" ||
    die "TinyGPU.app failed codesign --verify --deep --strict"
  # Capture the whole output before matching it: under pipefail, `codesign ... | grep -q`
  # fails when grep exits on the match and codesign is killed by SIGPIPE.
  sig_out="$(/usr/bin/codesign -dv --verbose=2 "$app" 2>&1)" ||
    die "TinyGPU.app codesign inspection failed"
  grep -qxF "TeamIdentifier=${TINYGPU_TEAM_ID}" <<<"$sig_out" ||
    die "TinyGPU.app TeamIdentifier mismatch (expected ${TINYGPU_TEAM_ID}); refusing to use it"
}

install_tinygpu_app() {
  if [[ -d "$TINYGPU_APP" ]]; then
    echo "    Verifying existing TinyGPU.app signature (TeamIdentifier=${TINYGPU_TEAM_ID})..."
    verify_tinygpu_signature "$TINYGPU_APP"
    echo "    TinyGPU.app already present at $TINYGPU_APP"
    return 0
  fi

  step "Installing unmodified Apple-signed TinyGPU.app"
  _TINYGPU_TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/macrdna-tinygpu.XXXXXX")"
  trap cleanup_tinygpu_tmp EXIT
  local zip_path="$_TINYGPU_TMP_DIR/TinyGPU.zip"
  local stage_dir="$_TINYGPU_TMP_DIR/stage"
  mkdir -p "$stage_dir"

  echo "    Downloading pinned TinyGPU.zip (${TINYGPU_PINNED_COMMIT})..."
  /usr/bin/curl -fsSL "$TINYGPU_ZIP_URL" -o "$zip_path"
  echo "    Verifying TinyGPU.zip SHA-256..."
  local actual_sha256
  actual_sha256="$(/usr/bin/shasum -a 256 "$zip_path" | awk '{print $1}' | tr '[:upper:]' '[:lower:]')"
  if [[ "$actual_sha256" != "$TINYGPU_ZIP_SHA256" ]]; then
    die "TinyGPU.zip SHA-256 mismatch (expected ${TINYGPU_ZIP_SHA256}, got ${actual_sha256}); refusing to extract"
  fi
  /usr/bin/ditto -xk "$zip_path" "$stage_dir"
  local staged_app="$stage_dir/TinyGPU.app"
  [[ -d "$staged_app" ]] || die "TinyGPU.zip did not contain TinyGPU.app"

  echo "    Verifying Apple code signature and TeamIdentifier=${TINYGPU_TEAM_ID}..."
  verify_tinygpu_signature "$staged_app"

  local app_parent
  app_parent="$(dirname "$TINYGPU_APP")"
  if [[ -w "$app_parent" ]]; then
    /usr/bin/ditto "$staged_app" "$TINYGPU_APP"
  else
    echo "    Copying TinyGPU.app into $app_parent (sudo required)..."
    sudo /usr/bin/ditto "$staged_app" "$TINYGPU_APP"
  fi

  echo "    Activating TinyGPU DriverKit extension..."
  local rc=0
  "$TINYGPU_APP/Contents/MacOS/TinyGPU" install || rc=$?
  if [[ "$rc" -eq 0 ]]; then
    echo "    TinyGPU DriverKit extension installed and activated"
  elif [[ "$rc" -eq 4 ]]; then
    echo "    TinyGPU DriverKit extension requires user approval (exit code 4: needsApproval)."
    echo "    Enable it in:"
    echo "      System Settings > General > Login Items & Extensions > Driver Extensions > TinyGPU"
    echo "    (Continuing installation; run 'macrdna doctor' once approved.)"
  else
    echo "    Warning: TinyGPU install returned exit code $rc (continuing; check with 'macrdna doctor')." >&2
  fi
  cleanup_tinygpu_tmp
}

if (( NO_DEPS == 0 )); then
  # 1. Xcode Command Line Tools.
  # `clang --version` rejects the /usr/bin stub shim and unaccepted Xcode licenses.
  if ! command -v make >/dev/null 2>&1 || ! xcode-select -p >/dev/null 2>&1 || ! clang --version >/dev/null 2>&1; then
    step "Xcode Command Line Tools not detected"
    xcode-select --install || true
    rerun="$0"
    for _arg in "${ORIG_ARGS[@]+"${ORIG_ARGS[@]}"}"; do
      rerun+=" $(printf '%q' "$_arg")"
    done
    cat <<EOF >&2

Xcode Command Line Tools installation has been triggered.
Wait for the macOS installer dialog to finish (or accept the Xcode license with
'sudo xcodebuild -license'), then re-run:
  $rerun
EOF
    exit 1
  fi

  # 2. Homebrew and the formulas required by the selected runtimes. Homebrew
  # itself is only installed when at least one formula is needed.
  if [[ ${#BREW_FORMULAS[@]} -gt 0 ]]; then
    if ! command -v brew >/dev/null 2>&1; then
      step "Installing Homebrew (official non-interactive installer)"
      NONINTERACTIVE=1 /bin/bash -c "$(/usr/bin/curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)"
      if [[ -x "/opt/homebrew/bin/brew" ]]; then
        eval "$(/opt/homebrew/bin/brew shellenv)"
      elif [[ -x "/usr/local/bin/brew" ]]; then
        eval "$(/usr/local/bin/brew shellenv)"
      fi
      command -v brew >/dev/null 2>&1 || die "Homebrew installation completed but 'brew' is not on PATH"
    fi
    MISSING_FORMULAS=()
    for pkg in "${BREW_FORMULAS[@]}"; do
      if ! brew list --formula "$pkg" >/dev/null 2>&1; then
        MISSING_FORMULAS+=("$pkg")
      fi
    done
    if [[ ${#MISSING_FORMULAS[@]} -gt 0 ]]; then
      step "Installing missing Homebrew formulas: ${MISSING_FORMULAS[*]}"
      brew install "${MISSING_FORMULAS[@]}"
    fi
  fi

  # 3. Unmodified Apple-signed TinyGPU.app.
  install_tinygpu_app
fi

# ---------------------------------------------------------------------------
# Build and stage into a relocatable prefix
# ---------------------------------------------------------------------------
[[ -f "$SCRIPT_DIR/scripts/install-prefix.sh" ]] ||
  die "scripts/install-prefix.sh not found under $SCRIPT_DIR"

step "Building and staging macrdna into ${PREFIX}"
bash "$SCRIPT_DIR/scripts/install-prefix.sh" "${INSTALL_PREFIX_ARGS[@]}"

if (( REGISTER )) && [[ -x "${PREFIX}/bin/macrdna" ]]; then
  step "Registering SDK and Vulkan auto-discovery"
  "${PREFIX}/bin/macrdna" sdk register ||
    printf 'install.sh: warning: SDK auto-discovery registration failed (run "%s/bin/macrdna sdk register" later)\n' "$PREFIX" >&2
fi

step "macrdna installation complete"
if (( NO_SYMLINK )); then
  echo "  CLI binary: ${PREFIX}/bin/macrdna"
else
  echo "  CLI symlink: ${BIN_DIR}/macrdna -> ${PREFIX}/bin/macrdna"
  case ":$PATH:" in
    *":${BIN_DIR}:"*) ;;
    *)
      echo ""
      echo "  Add ${BIN_DIR} to your PATH:"
      echo "    export PATH=\"${BIN_DIR}:\$PATH\""
      ;;
  esac
fi
echo ""
echo "Next steps:"
echo "  macrdna doctor            # Verify SIP, TinyGPU.app, GPU, firmware, and macrdnad"
echo "  macrdna daemon            # Start macrdnad in the foreground"
echo "  macrdna service install   # Install a launchd LaunchAgent for login startup"
echo "  macrdna sdk env           # Print exports for building against the SDK"
