#!/usr/bin/env bash
#
# recipes/loom/install.sh — build amdf-info and loom-serve from the pinned
# ROCm/hrx-system for MacRDNA and install them into <prefix>/apps/loom/bin/.
#
# The recipe consumes only an installed MacRDNA SDK prefix (lib/libmlg_drm.dylib
# and its UAPI headers); it never reads a MacRDNA source or build tree. loom-serve
# embeds a web dashboard built with pnpm: this recipe installs pnpm@10.30.3 into
# its own tool directory inside the source checkout, so no global Node tooling
# is changed and the core MacRDNA build never needs Node.

set -euo pipefail
# Homebrew tools are found for non-interactive shells, but append them so a
# user's virtualenv or custom toolchain earlier on PATH still wins.
export PATH="$PATH:${HOMEBREW_PREFIX:+$HOMEBREW_PREFIX/bin:}/opt/homebrew/bin:/usr/local/bin"

APP="loom"
UPSTREAM_URL="${MACRDNA_HRX_URL:-https://github.com/ROCm/hrx-system.git}"
UPSTREAM_COMMIT="5fbb30ba847ffadf872e3f2fe527ad4f36f69180"
PNPM_VERSION="10.30.3"
PATCH_NAME="macrdna-macos-arm64.patch"
BINARIES=(amdf-info loom-serve)

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

usage() {
  cat <<EOF
Usage: install.sh [--prefix <dir>] [--reconfigure] [--dry-run] [-h|--help]

Build ROCm/hrx-system $UPSTREAM_COMMIT with the MacRDNA macOS arm64
patch (-DLOOM_BUILD=ON) and install ${BINARIES[*]} under <prefix>/apps/$APP/bin/.

Options:
  --prefix <dir>   MacRDNA SDK prefix (default: \$MACRDNA_HOME or ~/.local/macrdna)
  --reconfigure    run the CMake configuration again
  --dry-run        validate the SDK prefix and print the plan; change nothing
  -h, --help       show this help

Environment:
  MACRDNA_HOME            default SDK prefix
  MACRDNA_APP_SRC_DIR     hrx-system checkout (default: ~/.cache/macrdna/src/$APP)
  MACRDNA_LIBDRM_MLG_DIR  prefix holding lib/libmlg_drm.dylib and
                          include/macrdna-uapi (default: the SDK prefix)
  MACRDNA_HRX_PATCH       path to $PATCH_NAME (default: searched in
                          <prefix>/share/macrdna/patches/hrx-system and the
                          MacRDNA source tree this recipe ships in)

Needs: git, cmake, ninja, python3, Node.js with npm (pnpm@$PNPM_VERSION is
installed locally inside the checkout) (brew install cmake ninja node).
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
TOOLS="$SRC/.macrdna-tools"
DEST="$PREFIX/apps/$APP/bin"

LIBDRM_DIR="${MACRDNA_LIBDRM_MLG_DIR:-$PREFIX}"
LIBDRM_DIR="${LIBDRM_DIR%/}"
LIBMLG="$LIBDRM_DIR/lib/libmlg_drm.dylib"
UAPI="$LIBDRM_DIR/include/macrdna-uapi"

PATCH=""
patch_candidates=()
[[ -z "${MACRDNA_HRX_PATCH:-}" ]] || patch_candidates+=("$MACRDNA_HRX_PATCH")
patch_candidates+=(
  "$PREFIX/share/macrdna/patches/hrx-system/$PATCH_NAME"
  "$SCRIPT_DIR/../../patches/hrx-system/$PATCH_NAME"
  "$SCRIPT_DIR/patches/$PATCH_NAME"
)
for candidate in "${patch_candidates[@]}"; do
  if [[ -f "$candidate" ]]; then PATCH="$(cd "$(dirname "$candidate")" && pwd)/$(basename "$candidate")"; break; fi
done
[[ -n "$PATCH" ]] || die "$PATCH_NAME not found (looked in: ${patch_candidates[*]})"

# --- SDK prerequisites ------------------------------------------------------
[[ -f "$LIBMLG" ]] ||
  die "the MacRDNA DRM library is missing: $LIBMLG
    Install the SDK first (./install.sh) or pass --prefix <sdk prefix> (or set MACRDNA_LIBDRM_MLG_DIR)."

# Host build tools and SDK headers: an install needs them; a dry run only reports them.
missing=()
[[ -d "$UAPI" ]] || missing+=("MacRDNA UAPI headers: $UAPI (stage them in the SDK prefix or set MACRDNA_LIBDRM_MLG_DIR)")
command -v git >/dev/null || missing+=("git")
command -v cmake >/dev/null || missing+=("cmake (brew install cmake)")
command -v ninja >/dev/null || missing+=("ninja (brew install ninja)")
command -v python3 >/dev/null || missing+=("python3")
command -v node >/dev/null || missing+=("node (brew install node)")
command -v npm >/dev/null || missing+=("npm (brew install node)")

MIN_VERSION="${MACOS_MIN_VERSION:-${MACOSX_DEPLOYMENT_TARGET:-15.0}}"
cmake_args=(
  -G Ninja
  -DCMAKE_BUILD_TYPE=Release
  -DCMAKE_OSX_DEPLOYMENT_TARGET="$MIN_VERSION"
  -DIREE_HAL_DRIVER_DEFAULTS=OFF
  -DIREE_HAL_DRIVER_AMD=ON
  -DIREE_HAL_DRIVER_AMD_GPU=ON
  -DIREE_HAL_DRIVER_AMD_XDNA=OFF
  -DIREE_HAL_DRIVER_TASK=ON
  -DAMDF_BUILD=ON
  -DAMDF_FAMILY_RDNA=ON
  -DAMDF_FAMILY_CDNA=ON
  -DAMDF_FAMILY_XDNA=OFF
  -DLOOM_BUILD=ON
  -DIREE_BUILD_TESTS=OFF
  -DIREE_BUILD_SAMPLES=OFF
  -DIREE_BUILD_DOCS=OFF
  -DIREE_BUILD_PYTHON_BINDINGS=OFF
  -DMACRDNA_LIBDRM_MLG_DIR="$LIBDRM_DIR"
)

if (( dry_run )); then
  step "MacRDNA recipe: $APP (dry run, nothing is changed)"
  note "prefix:          $PREFIX"
  note "libmlg_drm:      $LIBMLG (found)"
  note "uapi headers:    $UAPI"
  note "upstream:        $UPSTREAM_URL"
  note "pinned commit:   $UPSTREAM_COMMIT"
  note "patch:           $PATCH"
  note "checkout:        $SRC"
  note "build dir:       $BUILD"
  note "pnpm:            $PNPM_VERSION (installed into $TOOLS)"
  note "cmake flags:     ${cmake_args[*]}"
  note "targets:         ${BINARIES[*]}"
  note "install into:    $DEST"
  for bin in "${BINARIES[@]}"; do note "  $DEST/$bin"; done
  for item in "${missing[@]:-}"; do
    [[ -n "$item" ]] && warn "a real install needs: $item"
  done
  exit 0
fi

(( ${#missing[@]} == 0 )) || die "missing prerequisites:$(printf '\n    %s' "${missing[@]}")"

# --- Source checkout ----------------------------------------------------------
step "ROCm/hrx-system @ $UPSTREAM_COMMIT ($SRC)"
if [[ ! -d "$SRC/.git" ]]; then
  if [[ -e "$SRC" ]] && [[ -n "$(ls -A "$SRC" 2>/dev/null)" ]]; then
    die "$SRC exists and is not a git checkout (set MACRDNA_APP_SRC_DIR to another directory)"
  fi
  mkdir -p "$(dirname "$SRC")"
  git clone --filter=blob:none --no-checkout "$UPSTREAM_URL" "$SRC"
  git -C "$SRC" checkout --quiet --detach "$UPSTREAM_COMMIT"
  git -C "$SRC" submodule update --init --recursive --depth 1
else
  cur="$(git -C "$SRC" rev-parse HEAD)"
  [[ "$cur" == "$UPSTREAM_COMMIT" ]] ||
    die "$SRC is at $cur (expected $UPSTREAM_COMMIT); remove it or set MACRDNA_APP_SRC_DIR"
fi

step "Applying MacRDNA macOS arm64 patch"
if git -C "$SRC" apply --reverse --check "$PATCH" 2>/dev/null; then
  note "patch already applied"
else
  git -C "$SRC" apply --check "$PATCH" ||
    die "$PATCH_NAME does not apply to $SRC; the checkout has local changes (remove it to start over)"
  git -C "$SRC" apply "$PATCH"
  note "applied $PATCH_NAME"
fi

# --- pnpm, isolated to this recipe ----------------------------------------------
step "pnpm@$PNPM_VERSION (local to $TOOLS)"
mkdir -p "$TOOLS"
export PNPM_HOME="$TOOLS/pnpm-home"
export npm_config_store_dir="$TOOLS/pnpm-store"
export npm_config_cache="$TOOLS/npm-cache"
export XDG_CACHE_HOME="$TOOLS/xdg/cache"
export XDG_DATA_HOME="$TOOLS/xdg/data"
export XDG_STATE_HOME="$TOOLS/xdg/state"
export npm_config_update_notifier=false
export PATH="$TOOLS/node_modules/.bin:$PATH"
mkdir -p "$PNPM_HOME" "$npm_config_store_dir" "$XDG_CACHE_HOME" "$XDG_DATA_HOME" "$XDG_STATE_HOME"

local_pnpm="$TOOLS/node_modules/.bin/pnpm"
if [[ ! -x "$local_pnpm" ]] || [[ "$("$local_pnpm" --version 2>/dev/null || true)" != "$PNPM_VERSION" ]]; then
  npm install --prefix "$TOOLS" --no-audit --no-fund --no-save --loglevel=error "pnpm@$PNPM_VERSION"
fi
[[ "$("$local_pnpm" --version)" == "$PNPM_VERSION" ]] || die "pnpm $PNPM_VERSION was not installed in $TOOLS"
note "$local_pnpm ($PNPM_VERSION)"

# --- Configure & build ----------------------------------------------------------
need_configure=0
if [[ ! -f "$BUILD/CMakeCache.txt" ]] || (( reconfigure )); then
  need_configure=1
elif ! grep -q '^LOOM_BUILD:BOOL=ON$' "$BUILD/CMakeCache.txt" ||
     ! grep -q "^MACRDNA_LIBDRM_MLG_DIR:PATH=$LIBDRM_DIR\$" "$BUILD/CMakeCache.txt"; then
  need_configure=1
fi

if (( need_configure )); then
  step "Configuring hrx-system (LOOM_BUILD=ON, libmlg_drm from $LIBDRM_DIR)"
  cmake -S "$SRC" -B "$BUILD" "${cmake_args[@]}"
fi

# Resolve a target name from the generated build: the short tool name when it is
# one, else the unique target ending in _<name>.
resolve_target() {
  local name="$1" all found
  all="$(ninja -C "$BUILD" -t targets all 2>/dev/null | sed -n 's/^\([^:]*\): .*/\1/p')"
  if grep -Fxq -- "$name" <<<"$all"; then
    found="$name"
  else
    found="$(awk -v n="$name" '$0 ~ ("[/_]" n "$") { print; exit }' <<<"$all")"
  fi
  [[ -n "$found" ]] || die "no CMake target for $name in $BUILD"
  printf '%s\n' "$found"
}

targets=()
for bin in "${BINARIES[@]}"; do targets+=("$(resolve_target "$bin")"); done

step "Building ${BINARIES[*]}"
ninja -C "$BUILD" -j "$(sysctl -n hw.ncpu)" "${targets[@]}"

# --- Install ----------------------------------------------------------------------
find_built() {
  find "$BUILD" -type f -name "$1" -perm -u+x -not -path '*/CMakeFiles/*' 2>/dev/null | head -n 1
}

# bundle_deps <installed-binary>: copy the shared libraries a binary links from
# the build tree next to it (the build tree is not installed) and point the
# binary at them. SDK libraries found under <libdrm dir>/lib stay where they are.
bundle_deps() {
  local target="$1" dep name src
  while IFS= read -r dep; do
    case "$dep" in
      @rpath/*) name="${dep#@rpath/}"; src="$(find "$BUILD" -name "$(basename "$name")" \( -type f -o -type l \) 2>/dev/null | head -n 1)" ;;
      "$BUILD"/*|"$SRC"/*) name="$(basename "$dep")"; src="$dep" ;;
      *) continue ;;
    esac
    [[ -n "$src" ]] || continue
    name="$(basename "$name")"
    if [[ ! -f "$DEST/$name" ]]; then
      cp -L "$src" "$DEST/$name"
      chmod 0755 "$DEST/$name"
      install_name_tool -id "@rpath/$name" "$DEST/$name"
      bundle_deps "$DEST/$name"
    fi
    install_name_tool -change "$dep" "@rpath/$name" "$target"
  done < <(otool -L "$target" | tail -n +2 | awk '{print $1}')
  install_name_tool -add_rpath "@loader_path" "$target" 2>/dev/null || true
  codesign --force --sign - "$target" >/dev/null 2>&1 || true
}

step "Installing into $DEST"
mkdir -p "$DEST"
for bin in "${BINARIES[@]}"; do
  built="$(find_built "$bin")"
  [[ -n "$built" ]] || die "$bin was not built (not found under $BUILD)"
  install -m 0755 "$built" "$DEST/.$bin.tmp"
  bundle_deps "$DEST/.$bin.tmp"
  mv -f "$DEST/.$bin.tmp" "$DEST/$bin"
  note "$DEST/$bin"
done

step "loom ready"
note "info:  $PREFIX/bin/macrdna app run $APP -- amdf-info --activate --details"
note "serve: $PREFIX/bin/macrdna app serve $APP -- --model=<model dir>"
