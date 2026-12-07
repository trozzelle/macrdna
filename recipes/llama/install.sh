#!/usr/bin/env bash
#
# recipes/llama/install.sh — build the pinned llama.cpp for MacRDNA and install
# its tools into <prefix>/apps/llama/bin/.
#
# The recipe consumes only an installed MacRDNA SDK prefix; it never reads a
# MacRDNA source or build tree. It fetches llama.cpp b11379, applies the bundled
# sched-staged-inputs.patch (inputs are queued in the backend stream instead of
# one blocking Vulkan submit per input), and builds the Vulkan backend (run on
# the AMD GPU through the MacRDNA RADV ICD) together with the Metal backend (for
# the single-process Apple Silicon + AMD split).

set -euo pipefail
# Homebrew tools are found for non-interactive shells, but append them so a
# user's virtualenv or custom toolchain earlier on PATH still wins.
export PATH="$PATH:${HOMEBREW_PREFIX:+$HOMEBREW_PREFIX/bin:}/opt/homebrew/bin:/usr/local/bin"

APP="llama"
UPSTREAM_URL="${MACRDNA_LLAMA_URL:-https://github.com/ggml-org/llama.cpp.git}"
UPSTREAM_TAG="b11379"
UPSTREAM_COMMIT="1537a0a8b2f8711d840878b0a0677ab2213c882c"
PATCH_NAME="sched-staged-inputs.patch"
BINARIES=(llama-server llama-cli llama-completion llama-bench test-backend-ops test-backend-sched-inputs)

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

usage() {
  cat <<EOF
Usage: install.sh [--prefix <dir>] [--vulkan-only] [--reconfigure] [--dry-run] [-h|--help]

Build llama.cpp $UPSTREAM_TAG ($UPSTREAM_COMMIT) with the MacRDNA
sched-staged-inputs patch and install it under <prefix>/apps/$APP/bin/.

Options:
  --prefix <dir>   MacRDNA SDK prefix (default: \$MACRDNA_HOME or ~/.local/macrdna)
  --vulkan-only    build without the Metal backend (-DGGML_METAL=OFF)
  --reconfigure    run the CMake configuration again
  --dry-run        validate the SDK prefix and print the plan; change nothing
  -h, --help       show this help

Builds -DGGML_VULKAN=ON -DGGML_METAL=ON -DLLAMA_BUILD_SERVER=ON
-DLLAMA_BUILD_TESTS=ON and installs:
  ${BINARIES[*]}

Environment:
  MACRDNA_HOME          default SDK prefix
  MACRDNA_APP_SRC_DIR   llama.cpp checkout (default: ~/.cache/macrdna/src/$APP)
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
vulkan_only=0
while (( $# )); do
  case "$1" in
    --prefix)
      [[ $# -ge 2 && -n "$2" ]] || usage_error "--prefix needs a directory"
      PREFIX="$2"; shift 2 ;;
    --prefix=*) PREFIX="${1#--prefix=}"; [[ -n "$PREFIX" ]] || usage_error "--prefix needs a directory"; shift ;;
    --vulkan-only) vulkan_only=1; shift ;;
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

PATCH=""
for candidate in "$SCRIPT_DIR/patches/$PATCH_NAME" "$PREFIX/share/macrdna/patches/llama.cpp/$PATCH_NAME"; do
  if [[ -f "$candidate" ]]; then PATCH="$candidate"; break; fi
done
[[ -n "$PATCH" ]] || die "$PATCH_NAME not found (looked in $SCRIPT_DIR/patches and $PREFIX/share/macrdna/patches/llama.cpp)"

if (( vulkan_only )); then metal=OFF; else metal=ON; fi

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
  -DBUILD_SHARED_LIBS=OFF
  -DGGML_VULKAN=ON
  -DGGML_METAL="$metal"
  -DGGML_METAL_EMBED_LIBRARY=ON
  -DGGML_BLAS=OFF
  -DGGML_NATIVE=ON
  -DLLAMA_CURL=OFF
  -DLLAMA_BUILD_TESTS=ON
  -DLLAMA_BUILD_TOOLS=ON
  -DLLAMA_BUILD_EXAMPLES=OFF
  -DLLAMA_BUILD_SERVER=ON
  -DCMAKE_RUNTIME_OUTPUT_DIRECTORY="$BUILD/bin"
)

if (( dry_run )); then
  step "MacRDNA recipe: $APP (dry run, nothing is changed)"
  note "prefix:          $PREFIX"
  note "vulkan icd:      $ICD (found)"
  note "upstream:        $UPSTREAM_URL"
  note "pinned tag:      $UPSTREAM_TAG"
  note "pinned commit:   $UPSTREAM_COMMIT"
  note "patch:           $PATCH"
  note "checkout:        $SRC"
  note "build dir:       $BUILD"
  note "cmake flags:     ${cmake_args[*]} ${vk_args[*]:-}"
  note "targets:         ${BINARIES[*]}"
  note "install into:    $DEST"
  for bin in "${BINARIES[@]}"; do note "  $DEST/$bin"; done
  for tool in "${missing_tools[@]:-}"; do
    [[ -n "$tool" ]] && warn "a real install needs: $tool"
  done
  exit 0
fi

(( ${#missing_tools[@]} == 0 )) || die "missing build prerequisites:$(printf '\n    %s' "${missing_tools[@]}")"

# --- Source checkout ----------------------------------------------------------
step "llama.cpp $UPSTREAM_TAG ($SRC)"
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
SRC="$(cd "$SRC" && pwd -P)"
BUILD="$SRC/build-macrdna"

step "Applying $PATCH_NAME"
if git -C "$SRC" apply --reverse --check "$PATCH" 2>/dev/null; then
  note "patch already applied"
else
  git -C "$SRC" apply --check "$PATCH" ||
    die "$PATCH_NAME does not apply to $SRC; the checkout has local changes (remove it to start over)"
  git -C "$SRC" apply "$PATCH"
  note "applied $PATCH_NAME"
fi

# --- Configure & build ----------------------------------------------------------
need_configure=0
if [[ ! -f "$BUILD/CMakeCache.txt" ]] || (( reconfigure )); then
  need_configure=1
elif ! grep -q "^GGML_METAL:BOOL=$metal\$" "$BUILD/CMakeCache.txt" ||
     ! grep -q '^GGML_VULKAN:BOOL=ON$' "$BUILD/CMakeCache.txt"; then
  need_configure=1
fi

if (( need_configure )); then
  step "Configuring (GGML_VULKAN=ON GGML_METAL=$metal)"
  cmake -S "$SRC" -B "$BUILD" "${cmake_args[@]}" "${vk_args[@]}"
fi

step "Building ${BINARIES[*]}"
cmake --build "$BUILD" --config Release -j "$(sysctl -n hw.ncpu)" --target "${BINARIES[@]}"

# --- Install ----------------------------------------------------------------------
step "Installing into $DEST"
mkdir -p "$DEST"
for bin in "${BINARIES[@]}"; do
  built="$BUILD/bin/$bin"
  [[ -x "$built" ]] || die "$bin was not built ($built)"
  install -m 0755 "$built" "$DEST/.$bin.tmp"
  mv -f "$DEST/.$bin.tmp" "$DEST/$bin"
  note "$DEST/$bin"
done

step "llama.cpp ready"
note "run: $PREFIX/bin/macrdna app bench $APP --model <model.gguf>"
note "run: $PREFIX/bin/macrdna exec vulkan -- $DEST/test-backend-ops test -o ADD"
