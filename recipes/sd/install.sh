#!/usr/bin/env bash
#
# recipes/sd/install.sh — build the pinned stable-diffusion.cpp for MacRDNA and
# install sd-cli (and sd-server when the pinned commit builds it) into
# <prefix>/apps/sd/bin/.
#
# The recipe consumes only an installed MacRDNA SDK prefix; it never reads a
# MacRDNA source or build tree. The Vulkan backend runs on the AMD GPU through
# the MacRDNA RADV ICD (see run.sh).

set -euo pipefail
# Homebrew tools are found for non-interactive shells, but append them so a
# user's virtualenv or custom toolchain earlier on PATH still wins.
export PATH="$PATH:${HOMEBREW_PREFIX:+$HOMEBREW_PREFIX/bin:}/opt/homebrew/bin:/usr/local/bin"

APP="sd"
UPSTREAM_URL="${MACRDNA_SD_URL:-https://github.com/leejet/stable-diffusion.cpp.git}"
UPSTREAM_TAG="master-1203-da1c031"
UPSTREAM_COMMIT="da1c031c0b1b0d3c4ee1a8fdfaa124be8eb8c723"
# Submodules the Vulkan CPU/GPU build needs; the CUDA-only cutlass tree and the
# web-UI frontend (built with pnpm) are deliberately left out.
SUBMODULES=(ggml thirdparty/libwebp thirdparty/libwebm)
REQUIRED_BINARIES=(sd-cli)
OPTIONAL_BINARIES=(sd-server)

usage() {
  cat <<EOF
Usage: install.sh [--prefix <dir>] [--reconfigure] [--dry-run] [-h|--help]

Build stable-diffusion.cpp $UPSTREAM_TAG ($UPSTREAM_COMMIT)
with the Vulkan backend and install it under <prefix>/apps/$APP/bin/.

Options:
  --prefix <dir>   MacRDNA SDK prefix (default: \$MACRDNA_HOME or ~/.local/macrdna)
  --reconfigure    run the CMake configuration again
  --dry-run        validate the SDK prefix and print the plan; change nothing
  -h, --help       show this help

Builds -DSD_VULKAN=ON and installs ${REQUIRED_BINARIES[*]} (plus ${OPTIONAL_BINARIES[*]}
when the pinned commit provides it).

Environment:
  MACRDNA_HOME          default SDK prefix
  MACRDNA_APP_SRC_DIR   stable-diffusion.cpp checkout (default: ~/.cache/macrdna/src/$APP)
  VULKAN_SDK            use this Vulkan SDK instead of Homebrew's loader/headers

Needs: git, cmake, a C++ toolchain, Homebrew vulkan-loader, vulkan-headers and
shaderc (brew install cmake vulkan-loader vulkan-headers shaderc).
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

case "$PREFIX" in /*) ;; *) PREFIX="$PWD/$PREFIX" ;; esac
PREFIX="${PREFIX%/}"

SRC="${MACRDNA_APP_SRC_DIR:-$HOME/.cache/macrdna/src/$APP}"
BUILD="$SRC/build-macrdna"
DEST="$PREFIX/apps/$APP/bin"
ICD="$PREFIX/share/vulkan/icd.d/radeon_icd.json"

# --- SDK prerequisites ------------------------------------------------------
[[ -f "$ICD" ]] ||
  die "the MacRDNA Vulkan ICD is missing: $ICD
    Install the SDK runtime first (macrdna runtime install radv, or ./install.sh) or pass --prefix <sdk prefix>."

# Host build tools: an install needs them; a dry run only reports them.
missing_tools=()
command -v git >/dev/null || missing_tools+=("git")
command -v cmake >/dev/null || missing_tools+=("cmake (brew install cmake)")
command -v glslc >/dev/null || [[ -x "${VULKAN_SDK:-/nonexistent}/bin/glslc" ]] ||
  missing_tools+=("glslc (brew install shaderc)")

vk_args=()
vk_problem=""
if [[ -n "${VULKAN_SDK:-}" ]]; then
  vk_args+=(-DVulkan_INCLUDE_DIR="$VULKAN_SDK/include" -DVulkan_LIBRARY="$VULKAN_SDK/lib/libvulkan.dylib")
  [[ -x "$VULKAN_SDK/bin/glslc" ]] && vk_args+=(-DVulkan_GLSLC_EXECUTABLE="$VULKAN_SDK/bin/glslc")
elif brew_prefix="$(brew --prefix 2>/dev/null)" && [[ -f "$brew_prefix/lib/libvulkan.dylib" ]]; then
  if [[ -f "$brew_prefix/include/vulkan/vulkan.h" ]]; then
    vk_args+=(-DVulkan_INCLUDE_DIR="$brew_prefix/include" -DVulkan_LIBRARY="$brew_prefix/lib/libvulkan.dylib")
  else
    vk_problem="Vulkan headers not found (brew install vulkan-headers)"
  fi
else
  vk_problem="the Vulkan loader was not found (brew install vulkan-loader vulkan-headers, or set VULKAN_SDK)"
fi
[[ -z "$vk_problem" ]] || missing_tools+=("$vk_problem")

cmake_args=(
  -DCMAKE_BUILD_TYPE=Release
  -DSD_VULKAN=ON
  -DSD_METAL=OFF
  -DSD_BUILD_EXAMPLES=ON
  -DSD_BUILD_SHARED_LIBS=OFF
  -DSD_OPENSSL=OFF
  -DSD_SERVER_BUILD_FRONTEND=OFF
  -DCMAKE_RUNTIME_OUTPUT_DIRECTORY="$BUILD/bin"
)

if (( dry_run )); then
  step "MacRDNA recipe: $APP (dry run, nothing is changed)"
  note "prefix:          $PREFIX"
  note "vulkan icd:      $ICD (found)"
  note "upstream:        $UPSTREAM_URL"
  note "pinned tag:      $UPSTREAM_TAG"
  note "pinned commit:   $UPSTREAM_COMMIT"
  note "submodules:      ${SUBMODULES[*]}"
  note "checkout:        $SRC"
  note "build dir:       $BUILD"
  note "cmake flags:     ${cmake_args[*]} ${vk_args[*]:-}"
  note "targets:         ${REQUIRED_BINARIES[*]} (required), ${OPTIONAL_BINARIES[*]} (when built)"
  note "install into:    $DEST"
  for bin in "${REQUIRED_BINARIES[@]}" "${OPTIONAL_BINARIES[@]}"; do note "  $DEST/$bin"; done
  for tool in "${missing_tools[@]:-}"; do
    [[ -n "$tool" ]] && warn "a real install needs: $tool"
  done
  exit 0
fi

(( ${#missing_tools[@]} == 0 )) || die "missing build prerequisites:$(printf '\n    %s' "${missing_tools[@]}")"

# --- Source checkout ----------------------------------------------------------
step "stable-diffusion.cpp $UPSTREAM_TAG ($SRC)"
if [[ ! -d "$SRC/.git" ]]; then
  if [[ -e "$SRC" ]] && [[ -n "$(ls -A "$SRC" 2>/dev/null)" ]]; then
    die "$SRC exists and is not a git checkout (set MACRDNA_APP_SRC_DIR to another directory)"
  fi
  mkdir -p "$(dirname "$SRC")"
  git clone --filter=blob:none --no-checkout "$UPSTREAM_URL" "$SRC"
  if ! git -C "$SRC" checkout --quiet --detach "$UPSTREAM_COMMIT" 2>/dev/null; then
    git -C "$SRC" fetch --quiet origin "$UPSTREAM_COMMIT"
    git -C "$SRC" checkout --quiet --detach "$UPSTREAM_COMMIT"
  fi
else
  cur="$(git -C "$SRC" rev-parse HEAD)"
  [[ "$cur" == "$UPSTREAM_COMMIT" ]] ||
    die "$SRC is at $cur (expected $UPSTREAM_COMMIT); remove it or set MACRDNA_APP_SRC_DIR"
fi
note "at $UPSTREAM_COMMIT"

step "Submodules (${SUBMODULES[*]})"
git -C "$SRC" submodule update --init --depth 1 -- "${SUBMODULES[@]}" ||
  git -C "$SRC" submodule update --init -- "${SUBMODULES[@]}"

# --- Configure & build ----------------------------------------------------------
need_configure=0
if [[ ! -f "$BUILD/CMakeCache.txt" ]] || (( reconfigure )); then
  need_configure=1
elif ! grep -q '^SD_VULKAN:BOOL=ON$' "$BUILD/CMakeCache.txt"; then
  need_configure=1
fi

if (( need_configure )); then
  step "Configuring (SD_VULKAN=ON)"
  cmake -S "$SRC" -B "$BUILD" "${cmake_args[@]}" "${vk_args[@]}"
fi

targets=("${REQUIRED_BINARIES[@]}")
available="$(cmake --build "$BUILD" --target help 2>/dev/null || true)"
for opt in "${OPTIONAL_BINARIES[@]}"; do
  if grep -Eq "^(\.\.\. )?$opt(:| |\$)" <<<"$available"; then
    targets+=("$opt")
  else
    warn "the pinned commit has no $opt target; skipping it"
  fi
done

step "Building ${targets[*]}"
cmake --build "$BUILD" --config Release -j "$(sysctl -n hw.ncpu)" --target "${targets[@]}"

# --- Install ----------------------------------------------------------------------
step "Installing into $DEST"
mkdir -p "$DEST"
for bin in "${targets[@]}"; do
  built="$BUILD/bin/$bin"
  [[ -x "$built" ]] || die "$bin was not built ($built)"
  install -m 0755 "$built" "$DEST/.$bin.tmp"
  mv -f "$DEST/.$bin.tmp" "$DEST/$bin"
  note "$DEST/$bin"
done

step "stable-diffusion.cpp ready"
note "run: $PREFIX/bin/macrdna app run $APP -- --help"
