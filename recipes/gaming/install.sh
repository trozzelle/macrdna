#!/usr/bin/env bash
#
# recipes/gaming/install.sh — fetch pinned DXVK and vkd3d-proton release DLLs, build a
# pinned universal (arm64 + x86_64) Khronos Vulkan loader, and install the macrdna-wine
# launcher into <prefix>/apps/gaming/bin/.
#
# Consumes only an installed MacRDNA SDK prefix; never reads a source or build tree.

set -euo pipefail
export PATH="$PATH:${HOMEBREW_PREFIX:+$HOMEBREW_PREFIX/bin:}/opt/homebrew/bin:/usr/local/bin"

APP="gaming"
DXVK_VERSION="2.6.1"
DXVK_URL="${MACRDNA_DXVK_URL:-https://github.com/doitsujin/dxvk/releases/download/v${DXVK_VERSION}/dxvk-${DXVK_VERSION}.tar.gz}"
DXVK_SHA256="${MACRDNA_DXVK_SHA256:-7ee0bef415910c943d3bda47d9d6821b9c8ca7a74f1e9f6151707d268cf3ce7f}"
VKD3D_VERSION="2.14.1"
VKD3D_URL="${MACRDNA_VKD3D_URL:-https://github.com/HansKristian-Work/vkd3d-proton/releases/download/v${VKD3D_VERSION}/vkd3d-proton-${VKD3D_VERSION}.tar.zst}"
VKD3D_SHA256="${MACRDNA_VKD3D_SHA256:-ac70ccfe01d610b51ca67a0a44e4f24f5da29c665facc0c2faf47e0818d23168}"
VULKAN_LOADER_VERSION="1.4.363.0"
VULKAN_HEADERS_URL="${MACRDNA_VULKAN_HEADERS_URL:-https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/vulkan-sdk-${VULKAN_LOADER_VERSION}.tar.gz}"
VULKAN_HEADERS_SHA256="${MACRDNA_VULKAN_HEADERS_SHA256:-4a078be12bef21cfebc09d878b77a63cff9d68f899254a0b00d0e37ef73e7f7e}"
VULKAN_LOADER_URL="${MACRDNA_VULKAN_LOADER_URL:-https://github.com/KhronosGroup/Vulkan-Loader/archive/refs/tags/vulkan-sdk-${VULKAN_LOADER_VERSION}.tar.gz}"
VULKAN_LOADER_SHA256="${MACRDNA_VULKAN_LOADER_SHA256:-941eff558fc74f248745fb7df367640cf89a8457f216dae498a74ae14b6ba6f7}"
# Client libraries a Wine process loads from the SDK; Rosetta 2 (x86_64) Wine needs an
# x86_64 slice in each of them.
CLIENT_LIBS=(libvulkan_radeon libmacrdna_wsi_metal libdrm_mlg libmlg_drm libmacrdna_metal)

usage() {
  cat <<EOF
Usage: install.sh [--prefix <dir>] [--reconfigure] [--dry-run] [--no-vulkan-loader] [-h|--help]

Stage pinned DXVK v${DXVK_VERSION} and vkd3d-proton v${VKD3D_VERSION} DLLs (SHA-256 verified),
build the pinned Khronos Vulkan-Loader v${VULKAN_LOADER_VERSION} as a universal (arm64 + x86_64)
libvulkan.1.dylib into <prefix>/apps/$APP/lib/, and install the macrdna-wine launcher into
<prefix>/apps/$APP/bin/.

Options:
  --prefix <dir>       MacRDNA SDK prefix (default: \$MACRDNA_HOME or ~/.local/macrdna)
  --reconfigure        re-download and re-extract the archives
  --dry-run            validate the SDK prefix and print the plan; change nothing
  --no-vulkan-loader   skip building the universal Vulkan loader
  -h, --help           show this help

Environment:
  MACRDNA_HOME          default SDK prefix
  MACRDNA_APP_SRC_DIR   archive cache directory (default: ~/.cache/macrdna/src/$APP)
  MACRDNA_DXVK_URL, MACRDNA_VKD3D_URL
  MACRDNA_VULKAN_HEADERS_URL, MACRDNA_VULKAN_LOADER_URL
                        archive locations (a mirror or a file:// URL)
  MACRDNA_DXVK_SHA256, MACRDNA_VKD3D_SHA256
  MACRDNA_VULKAN_HEADERS_SHA256, MACRDNA_VULKAN_LOADER_SHA256
                        SHA-256 the archives must match (default: the pinned releases;
                        set them together with a different archive URL)
  MACOS_MIN_VERSION     deployment target of the Vulkan loader (default:
                        \$MACOSX_DEPLOYMENT_TARGET or 15.0)

Needs: curl, tar, shasum and zstd (brew install zstd); the Vulkan loader build also needs
cmake (brew install cmake), lipo, install_name_tool, codesign and the Xcode command line tools.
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
build_vulkan_loader=1
while (( $# )); do
  case "$1" in
    --prefix)
      [[ $# -ge 2 && -n "$2" ]] || usage_error "--prefix needs a directory"
      PREFIX="$2"; shift 2 ;;
    --prefix=*) PREFIX="${1#--prefix=}"; [[ -n "$PREFIX" ]] || usage_error "--prefix needs a directory"; shift ;;
    --reconfigure) reconfigure=1; shift ;;
    --dry-run) dry_run=1; shift ;;
    --no-vulkan-loader) build_vulkan_loader=0; shift ;;
    -h|--help) usage; exit 0 ;;
    *) usage_error "unknown argument: $1" ;;
  esac
done

[[ "$DXVK_SHA256" =~ ^[0-9a-fA-F]{64}$ ]] || usage_error "MACRDNA_DXVK_SHA256 must be a SHA-256 digest (64 hex digits)"
[[ "$VKD3D_SHA256" =~ ^[0-9a-fA-F]{64}$ ]] || usage_error "MACRDNA_VKD3D_SHA256 must be a SHA-256 digest (64 hex digits)"
[[ "$VULKAN_HEADERS_SHA256" =~ ^[0-9a-fA-F]{64}$ ]] || usage_error "MACRDNA_VULKAN_HEADERS_SHA256 must be a SHA-256 digest (64 hex digits)"
[[ "$VULKAN_LOADER_SHA256" =~ ^[0-9a-fA-F]{64}$ ]] || usage_error "MACRDNA_VULKAN_LOADER_SHA256 must be a SHA-256 digest (64 hex digits)"
DXVK_SHA256="$(printf '%s' "$DXVK_SHA256" | tr 'A-F' 'a-f')"
VKD3D_SHA256="$(printf '%s' "$VKD3D_SHA256" | tr 'A-F' 'a-f')"
VULKAN_HEADERS_SHA256="$(printf '%s' "$VULKAN_HEADERS_SHA256" | tr 'A-F' 'a-f')"
VULKAN_LOADER_SHA256="$(printf '%s' "$VULKAN_LOADER_SHA256" | tr 'A-F' 'a-f')"

case "$PREFIX" in /*) ;; *) PREFIX="$PWD/$PREFIX" ;; esac
PREFIX="${PREFIX%/}"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CACHE="${MACRDNA_APP_SRC_DIR:-$HOME/.cache/macrdna/src/$APP}"
DEST="$PREFIX/apps/$APP/bin"
DLL_ROOT="$PREFIX/apps/$APP/dlls"
LIB_ROOT="$PREFIX/apps/$APP/lib"
BENCH_ROOT="$PREFIX/apps/$APP/bench"
MACOS_MIN_VERSION="${MACOS_MIN_VERSION:-${MACOSX_DEPLOYMENT_TARGET:-15.0}}"
ICD="$PREFIX/share/vulkan/icd.d/radeon_icd.json"

[[ -f "$ICD" ]] ||
  die "the MacRDNA Vulkan ICD is missing: $ICD
    Install the SDK runtime first (macrdna runtime install radv, or ./install.sh) or pass --prefix <sdk prefix>."

# Architectures of the driver and its client libraries; list the ones without an x86_64 slice.
arch_info="unknown"
x86_gaps=()
for name in "${CLIENT_LIBS[@]}"; do
  if [[ ! -f "$PREFIX/lib/$name.dylib" ]]; then
    x86_gaps+=("$name (not installed)")
    continue
  fi
  lib_archs="unknown"
  if command -v lipo >/dev/null 2>&1; then
    lib_archs="$(lipo -archs "$PREFIX/lib/$name.dylib" 2>/dev/null || echo unknown)"
  fi
  [[ "$name" != libvulkan_radeon ]] || arch_info="$lib_archs"
  case " $lib_archs " in
    *" x86_64 "*) ;;
    *) x86_gaps+=("$name") ;;
  esac
done
if (( ${#x86_gaps[@]} )); then
  warn "no x86_64 slice for: ${x86_gaps[*]}
    Rosetta 2 (x86_64) Wine and CrossOver cannot use the RADV driver without them; native
    arm64 WoW64 Wine is unaffected. Rebuild the SDK with 'make radv-universal' and stage it
    again (see the gaming recipe README)."
fi

missing_tools=()
build_tools=(curl tar shasum zstd)
(( ! build_vulkan_loader )) || build_tools+=(cmake lipo install_name_tool codesign)
for tool in "${build_tools[@]}"; do
  command -v "$tool" >/dev/null 2>&1 || missing_tools+=("$tool")
done
if (( ${#missing_tools[@]} )); then
  tools_msg="required tool(s) not found: ${missing_tools[*]} (brew install zstd cmake; lipo, install_name_tool and codesign come with the Xcode command line tools; --no-vulkan-loader skips the loader build)"
  if (( dry_run )); then warn "$tools_msg; an install would stop here"; else die "$tools_msg"; fi
fi

if (( dry_run )); then
  step "Dry run ($APP)"
  note "prefix:       $PREFIX"
  note "icd:          $ICD"
  note "radv arches:  $arch_info"
  note "cache:        $CACHE"
  note "dxvk:         v$DXVK_VERSION ($DXVK_URL)"
  note "              sha256 $DXVK_SHA256"
  note "vkd3d-proton: v$VKD3D_VERSION ($VKD3D_URL)"
  note "              sha256 $VKD3D_SHA256"
  if (( build_vulkan_loader )); then
    note "vulkan-headers: v$VULKAN_LOADER_VERSION ($VULKAN_HEADERS_URL)"
    note "              sha256 $VULKAN_HEADERS_SHA256"
    note "vulkan-loader: v$VULKAN_LOADER_VERSION ($VULKAN_LOADER_URL)"
    note "              sha256 $VULKAN_LOADER_SHA256"
  fi
  note "install bin:  $DEST/macrdna-wine, $DEST/bench_micro"
  note "install dlls: $DLL_ROOT/{dxvk,vkd3d-proton}"
  note "install bench: $BENCH_ROOT/"
  if (( build_vulkan_loader )); then note "install lib:  $LIB_ROOT/libvulkan.1.dylib"; fi
  exit 0
fi

# Downloads and the launcher are written to .tmp files first; remove whatever is left
# of them when the script stops, however it stops.
tmp_paths=()
cleanup() { (( ${#tmp_paths[@]} == 0 )) || rm -rf "${tmp_paths[@]}"; }
trap cleanup EXIT

sha256_of() { shasum -a 256 "$1" | awk '{print $1}'; }

# fetch_verified <label> <url> <archive> <sha256>: leave a copy of the archive at
# <archive> whose SHA-256 matches, reusing the cached copy when it still does.
fetch_verified() {
  local label="$1" url="$2" archive="$3" want="$4" got
  if [[ -f "$archive" && "$reconfigure" -eq 0 ]]; then
    got="$(sha256_of "$archive")"
    if [[ "$got" == "$want" ]]; then
      note "using cached ${archive##*/} (SHA-256 verified)"
      return 0
    fi
    note "cached ${archive##*/} does not match its SHA-256; downloading it again"
  fi
  tmp_paths+=("$archive.tmp")
  curl -fL --retry 3 -o "$archive.tmp" "$url" || die "could not download $label from $url"
  got="$(sha256_of "$archive.tmp")"
  [[ "$got" == "$want" ]] ||
    die "$label SHA-256 mismatch for $url
    expected $want
    got      $got"
  mv -f "$archive.tmp" "$archive"
  note "downloaded ${archive##*/} (SHA-256 verified)"
}

mkdir -p "$CACHE"

step "Fetching DXVK v$DXVK_VERSION"
dxvk_tgz="$CACHE/dxvk-${DXVK_VERSION}.tar.gz"
fetch_verified "DXVK" "$DXVK_URL" "$dxvk_tgz" "$DXVK_SHA256"

step "Fetching vkd3d-proton v$VKD3D_VERSION"
vkd3d_zst="$CACHE/vkd3d-proton-${VKD3D_VERSION}.tar.zst"
fetch_verified "vkd3d-proton" "$VKD3D_URL" "$vkd3d_zst" "$VKD3D_SHA256"

if (( build_vulkan_loader )); then
  step "Fetching Vulkan-Headers and Vulkan-Loader v$VULKAN_LOADER_VERSION"
  vk_headers_tgz="$CACHE/vulkan-headers-${VULKAN_LOADER_VERSION}.tar.gz"
  vk_loader_tgz="$CACHE/vulkan-loader-${VULKAN_LOADER_VERSION}.tar.gz"
  fetch_verified "Vulkan-Headers" "$VULKAN_HEADERS_URL" "$vk_headers_tgz" "$VULKAN_HEADERS_SHA256"
  fetch_verified "Vulkan-Loader" "$VULKAN_LOADER_URL" "$vk_loader_tgz" "$VULKAN_LOADER_SHA256"
fi

# Everything is built and unpacked in one scratch directory first and moved into
# <prefix>/apps/gaming only once all of it succeeded, so a failed Vulkan loader build or a
# bad archive leaves a fresh prefix untouched and an existing installation intact.
vk_build_tmp="$(mktemp -d "${TMPDIR:-/tmp}/macrdna-vkloader.XXXXXX")"
tmp_paths+=("$vk_build_tmp")
# vk_run <failure message> <command...>: run quietly, show the output only on failure.
vk_run() {
  local what="$1"; shift
  "$@" >"$vk_build_tmp/last.log" 2>&1 || { cat "$vk_build_tmp/last.log" >&2; die "$what"; }
}

if (( build_vulkan_loader )); then
  step "Building universal Vulkan loader v$VULKAN_LOADER_VERSION"
  mkdir -p "$vk_build_tmp/headers-src" "$vk_build_tmp/loader-src"
  tar -xzf "$vk_headers_tgz" --strip-components=1 -C "$vk_build_tmp/headers-src" ||
    die "could not extract $vk_headers_tgz"
  tar -xzf "$vk_loader_tgz" --strip-components=1 -C "$vk_build_tmp/loader-src" ||
    die "could not extract $vk_loader_tgz"

  note "installing the Vulkan headers"
  vk_run "could not configure Vulkan-Headers" \
    cmake -S "$vk_build_tmp/headers-src" -B "$vk_build_tmp/headers-build" \
      -DCMAKE_INSTALL_PREFIX="$vk_build_tmp/hdr" \
      -DVULKAN_HEADERS_ENABLE_TESTS=OFF -DVULKAN_HEADERS_ENABLE_MODULE=OFF
  vk_run "could not install Vulkan-Headers" cmake --install "$vk_build_tmp/headers-build"

  for vk_arch in arm64 x86_64; do
    note "building the $vk_arch slice"
    vk_run "could not configure Vulkan-Loader ($vk_arch)" \
      cmake -S "$vk_build_tmp/loader-src" -B "$vk_build_tmp/build-$vk_arch" \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_SYSTEM_NAME=Darwin \
        -DCMAKE_SYSTEM_PROCESSOR="$vk_arch" -DCMAKE_OSX_ARCHITECTURES="$vk_arch" \
        -DCMAKE_OSX_DEPLOYMENT_TARGET="$MACOS_MIN_VERSION" \
        -DCMAKE_PREFIX_PATH="$vk_build_tmp/hdr" \
        -DBUILD_TESTS=OFF -DLOADER_USE_UNSAFE_FILE_SEARCH=OFF
    vk_run "could not build Vulkan-Loader ($vk_arch)" \
      cmake --build "$vk_build_tmp/build-$vk_arch" --target vulkan \
        -j"$(sysctl -n hw.ncpu 2>/dev/null || echo 4)"
    [[ -f "$vk_build_tmp/build-$vk_arch/loader/libvulkan.1.dylib" ]] ||
      die "unexpected Vulkan-Loader build layout: build-$vk_arch/loader/libvulkan.1.dylib is missing"
  done

  lipo -create \
    "$vk_build_tmp/build-arm64/loader/libvulkan.1.dylib" \
    "$vk_build_tmp/build-x86_64/loader/libvulkan.1.dylib" \
    -output "$vk_build_tmp/libvulkan.1.dylib" || die "could not combine the Vulkan loader slices with lipo"
  install_name_tool -id "@rpath/libvulkan.1.dylib" "$vk_build_tmp/libvulkan.1.dylib" ||
    die "could not set the Vulkan loader install name"
  codesign --force --sign - "$vk_build_tmp/libvulkan.1.dylib" >/dev/null 2>&1 ||
    die "could not ad-hoc sign the Vulkan loader"
  chmod 755 "$vk_build_tmp/libvulkan.1.dylib"
fi

step "Extracting DLLs"
mkdir -p "$vk_build_tmp/dlls/dxvk" "$vk_build_tmp/dlls/vkd3d-proton"
tar -xzf "$dxvk_tgz" --strip-components=1 -C "$vk_build_tmp/dlls/dxvk" ||
  die "could not extract $dxvk_tgz"
zstd -dc "$vkd3d_zst" | tar -xf - --strip-components=1 -C "$vk_build_tmp/dlls/vkd3d-proton" ||
  die "could not extract $vkd3d_zst"
for dll in dxvk/x64/d3d11.dll dxvk/x64/dxgi.dll vkd3d-proton/x64/d3d12.dll; do
  [[ -f "$vk_build_tmp/dlls/$dll" ]] || die "unexpected archive layout: $dll is missing after extraction"
done

step "Building synthetic RADV microbenchmark (bench_micro)"
cc_bin="${CC:-cc}"
command -v "$cc_bin" >/dev/null 2>&1 || die "C compiler not found: $cc_bin"
vk_run "could not compile bench_micro" \
  "$cc_bin" -std=c11 -O2 -Wall -Wextra -Werror -mmacosx-version-min="$MACOS_MIN_VERSION" \
    -Wl,-rpath,@executable_path/../lib -Wl,-rpath,@executable_path/../../../lib \
    "$SCRIPT_DIR/bench_micro.c" -o "$vk_build_tmp/bench_micro"
if command -v codesign >/dev/null 2>&1; then
  codesign --force --sign - "$vk_build_tmp/bench_micro" >/dev/null 2>&1 || true
fi

mkdir -p "$vk_build_tmp/bench"
for bf in bench.py bench_session.py bench_route.py bench_capture.py bench_fixture.py bench_satisfactory.py bench_pad.c bench_window.c; do
  [[ -f "$SCRIPT_DIR/$bf" ]] || die "missing gaming bench file: $SCRIPT_DIR/$bf"
  cp -f "$SCRIPT_DIR/$bf" "$vk_build_tmp/bench/$bf"
done

# Nothing below can fail for a reason in the archives or the build: install the results.
step "Installing DLLs into $DLL_ROOT"
mkdir -p "$DEST" "$DLL_ROOT"
rm -rf "$DLL_ROOT/dxvk" "$DLL_ROOT/vkd3d-proton"
mv "$vk_build_tmp/dlls/dxvk" "$DLL_ROOT/dxvk"
mv "$vk_build_tmp/dlls/vkd3d-proton" "$DLL_ROOT/vkd3d-proton"

if (( build_vulkan_loader )); then
  step "Installing the Vulkan loader into $LIB_ROOT"
  mkdir -p "$LIB_ROOT"
  vk_lib_tmp="$LIB_ROOT/libvulkan.1.dylib.tmp"
  tmp_paths+=("$vk_lib_tmp")
  cp -f "$vk_build_tmp/libvulkan.1.dylib" "$vk_lib_tmp"
  mv -f "$vk_lib_tmp" "$LIB_ROOT/libvulkan.1.dylib"
  ln -sf libvulkan.1.dylib "$LIB_ROOT/libvulkan.dylib"
else
  # A loader staged by an earlier run would keep shadowing the system and SDK loaders.
  rm -f "$LIB_ROOT/libvulkan.1.dylib" "$LIB_ROOT/libvulkan.dylib"
fi

step "Installing macrdna-wine launcher into $DEST/macrdna-wine"
launcher_tmp="$DEST/macrdna-wine.tmp"
tmp_paths+=("$launcher_tmp")
cat > "$launcher_tmp" <<'WEOF'
#!/usr/bin/env bash
#
# macrdna-wine — run Wine or CrossOver with DXVK and vkd3d-proton staged into the Wine
# prefix or CrossOver bottle. Installed by the MacRDNA gaming recipe and started by its
# run.sh.

set -euo pipefail
export PATH="$PATH:${HOMEBREW_PREFIX:+$HOMEBREW_PREFIX/bin:}/opt/homebrew/bin:/usr/local/bin"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
APP_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
DLL_ROOT="$APP_ROOT/dlls"
LIB_ROOT="$APP_ROOT/lib"

die() { echo "macrdna-wine: $*" >&2; exit 1; }
warn() { echo "macrdna-wine: warning: $*" >&2; }

# dylib_has_arch <path> <arch>: <path> is a file with a <arch> slice (any file when lipo
# is not available to tell).
dylib_has_arch() {
  local archs
  [[ -f "$1" ]] || return 1
  command -v lipo >/dev/null 2>&1 || return 0
  archs="$(lipo -archs "$1" 2>/dev/null)" || return 1
  case " $archs " in *" $2 "*) return 0 ;; esac
  return 1
}

# find_vulkan_loader <arch>: the first Khronos libvulkan.1.dylib with a <arch> slice among
# the staged one, the SDK prefix, $VULKAN_SDK and the usual install directories.
find_vulkan_loader() {
  local cand
  for cand in \
    "$LIB_ROOT/libvulkan.1.dylib" \
    "$APP_ROOT/../../lib/libvulkan.1.dylib" \
    "${VULKAN_SDK:+$VULKAN_SDK/lib/libvulkan.1.dylib}" \
    "/usr/local/lib/libvulkan.1.dylib" \
    "/opt/homebrew/lib/libvulkan.1.dylib"; do
    if dylib_has_arch "$cand" "$1"; then printf '%s\n' "$cand"; return 0; fi
  done
  return 0
}

# cx_env_quote <string>: the string quoted for Perl's shellwords (CrossOver parses --env
# with it). Inside single quotes a backslash is literal, but outside them it escapes the
# next character, so each backslash and single quote is emitted outside the quotes.
cx_env_quote() {
  local s="$1" out="" pre ch
  while [[ "$s" == *[\\\']* ]]; do
    pre="${s%%[\\\']*}"
    ch="${s:${#pre}:1}"
    s="${s:$((${#pre} + 1))}"
    if [[ "$ch" == "'" ]]; then out="${out}${pre}'\\''"; else out="${out}${pre}'\\\\'"; fi
  done
  printf "'%s%s'" "$out" "$s"
}

wine_bin="${MACRDNA_WINE_BIN:-}"
if [[ -z "$wine_bin" ]]; then
  for cand in \
    "/Applications/CrossOver.app/Contents/SharedSupport/CrossOver/bin/wine" \
    "/opt/homebrew/bin/wine64" \
    "/opt/homebrew/bin/wine" \
    "/usr/local/bin/wine64" \
    "/usr/local/bin/wine"; do
    if [[ -x "$cand" ]]; then wine_bin="$cand"; break; fi
  done
fi
[[ -n "$wine_bin" ]] || wine_bin="$(command -v wine64 || command -v wine || true)"
[[ -n "$wine_bin" ]] || die "Wine or CrossOver not found (set MACRDNA_WINE_BIN)"
case "$wine_bin" in
  */*) ;;
  *) wine_bin="$(command -v "$wine_bin" || true)" ;;
esac
[[ -n "$wine_bin" && -x "$wine_bin" ]] || die "Wine executable not found or not executable: ${MACRDNA_WINE_BIN:-wine}"

# CrossOver ships `cxbottle` beside its `wine`. Its `wine` ignores WINEPREFIX (the bottle
# comes from --bottle, else $CX_BOTTLE, else "default"), discards WINEDLLOVERRIDES (only
# --dll sets them) and cannot create a bottle: `cxbottle --create` does.
cxbottle_bin="$(dirname "$wine_bin")/cxbottle"
is_crossover=0
if [[ -x "$cxbottle_bin" ]]; then is_crossover=1; fi

# cx_bottle_dir <name>: where the CrossOver bottle <name> lives. An absolute path is the
# bottle itself; otherwise it is the first CX_BOTTLE_PATH directory that holds the bottle
# (CrossOver's own lookup), else <name> under the first directory.
cx_bottle_dir() {
  local name="$1" rest dir first=""
  case "$name" in /*) printf '%s\n' "$name"; return ;; esac
  rest="${CX_BOTTLE_PATH:-$HOME/Library/Application Support/CrossOver/Bottles}:"
  while [[ -n "$rest" ]]; do
    dir="${rest%%:*}"; rest="${rest#*:}"
    [[ -n "$dir" ]] || continue
    if [[ -f "$dir/$name/system.reg" ]]; then printf '%s\n' "$dir/$name"; return; fi
    [[ -n "$first" ]] || first="$dir/$name"
  done
  printf '%s\n' "${first:-$HOME/Library/Application Support/CrossOver/Bottles/$name}"
}

# cx_bottle is the bottle CrossOver is told to use (empty: its own default); wine_prefix is
# the prefix the DLLs are staged into.
cx_bottle=""
if (( is_crossover )); then
  if [[ -n "${WINEPREFIX:-}" ]]; then
    case "$WINEPREFIX" in /*) cx_bottle="$WINEPREFIX" ;; *) cx_bottle="$PWD/$WINEPREFIX" ;; esac
    wine_prefix="$cx_bottle"
  elif [[ -n "${CX_BOTTLE:-}" ]]; then
    cx_bottle="$CX_BOTTLE"
    wine_prefix="$(cx_bottle_dir "$CX_BOTTLE")"
    [[ -f "$wine_prefix/system.reg" ]] ||
      warn "no CrossOver bottle found for CX_BOTTLE=$CX_BOTTLE; DXVK and vkd3d-proton are not staged"
  else
    wine_prefix="$(cx_bottle_dir default)"
  fi
else
  wine_prefix="${WINEPREFIX:-$HOME/.wine}"
fi
sys32="$wine_prefix/drive_c/windows/system32"
syswow64="$wine_prefix/drive_c/windows/syswow64"

# An explicit prefix that does not exist yet is created here so its DLLs can be staged
# before the first launch; a default prefix or a bottle named by CX_BOTTLE is left to Wine.
if [[ -n "${WINEPREFIX:-}" ]]; then
  if (( is_crossover )); then
    # A CrossOver bottle holds a registry, and cxbottle only creates a bottle where no
    # directory exists yet, so an empty directory is removed first.
    if [[ ! -f "$wine_prefix/system.reg" ]]; then
      rmdir "$wine_prefix" 2>/dev/null || true
      [[ ! -e "$wine_prefix" ]] || die "not a CrossOver bottle (and not empty): $wine_prefix"
      "$cxbottle_bin" --bottle "$wine_prefix" --create --template win10_64 ||
        die "could not create CrossOver bottle: $wine_prefix"
    fi
  elif [[ ! -d "$sys32" ]]; then
    "$wine_bin" wineboot -u || die "could not initialize the Wine prefix: $wine_prefix"
  fi
fi

# Copy the DLLs in <dir> into <dest> unless an identical copy is already there.
# Always replace symlinks atomically via a temp file so symlink targets are never written through.
stage_dlls() {
  local dir="$1" dest="$2" dll name target tmp
  for dll in "$dir"/*.dll; do
    [[ -f "$dll" ]] || continue
    name="${dll##*/}"
    target="$dest/$name"
    if [[ -L "$target" ]] || ! cmp -s "$dll" "$target"; then
      tmp="$(mktemp "$dest/.macrdna-dll.XXXXXX")" || die "could not stage $name into $dest"
      if cp -f "$dll" "$tmp" && mv -f "$tmp" "$target"; then
        :
      else
        rm -f "$tmp"
        die "could not stage $name into $dest"
      fi
    fi
  done
}

if [[ -d "$sys32" ]]; then
  stage_dlls "$DLL_ROOT/dxvk/x64" "$sys32"
  stage_dlls "$DLL_ROOT/vkd3d-proton/x64" "$sys32"
  # 32-bit games run through WoW64 and load the 32-bit builds from syswow64.
  if [[ -d "$syswow64" ]]; then
    stage_dlls "$DLL_ROOT/dxvk/x32" "$syswow64"
    stage_dlls "$DLL_ROOT/vkd3d-proton/x86" "$syswow64"
  fi
  export WINEDLLOVERRIDES="${WINEDLLOVERRIDES:+${WINEDLLOVERRIDES};}d3d8,d3d9,d3d10core,d3d11,d3d12,d3d12core,dxgi=n,b"
fi

# CrossOver's wine takes the bottle, the DLL overrides and the environment as options; `--`
# ends them. CrossOver applies --env after it has read the bottle's cxbottle.conf, so
# CX_GRAPHICS_BACKEND here wins over a bottle set to another backend without editing it. The
# default is wined3d because CrossOver's win32u.so honors CX_LIBVULKAN only when the active
# graphics backend is wined3d; dxvk, d3dmetal and dxmt make it force MoltenVK
# (libMoltenVK.dylib) or D3DMetal instead. The DXVK and vkd3d-proton DLLs staged above stay
# in charge of Direct3D 8-12 through the native-first overrides (--dll ...=n,b), so wined3d
# only supplies the Vulkan loader path. The caller's CX_GRAPHICS_BACKEND and CX_LIBVULKAN are
# kept, and a CX_ENV goes last so it still overrides these.
if (( is_crossover )); then
  # CrossOver loads libvulkan into its wineloader, so the loader needs that architecture.
  cx_loader_arch="x86_64"
  cx_wineloader="$(dirname "$wine_bin")/wineloader"
  if [[ -f "$cx_wineloader" ]] && command -v lipo >/dev/null 2>&1; then
    cx_wineloader_archs="$(lipo -archs "$cx_wineloader" 2>/dev/null || true)"
    case " $cx_wineloader_archs " in
      *" x86_64 "*) ;;
      *" arm64 "*) cx_loader_arch="arm64" ;;
    esac
  fi
  cx_libvulkan="${CX_LIBVULKAN:-}"
  [[ -n "$cx_libvulkan" ]] || cx_libvulkan="$(find_vulkan_loader "$cx_loader_arch")"
  if [[ -z "$cx_libvulkan" ]]; then
    warn "no $cx_loader_arch Khronos libvulkan.1.dylib found; CrossOver falls back to MoltenVK.
    Run 'macrdna app install gaming' to build one or set CX_LIBVULKAN to one."
  fi
  cx_graphics_backend="${CX_GRAPHICS_BACKEND:-wined3d}"
  export CX_GRAPHICS_BACKEND="$cx_graphics_backend"
  [[ -z "$cx_libvulkan" ]] || export CX_LIBVULKAN="$cx_libvulkan"
  # CrossOver's wine strips host environment variables when spawning Windows
  # processes, so forward any active Vulkan ICD / socket / HUD variables through --env.
  cx_settings=("CX_GRAPHICS_BACKEND=$cx_graphics_backend")
  [[ -z "$cx_libvulkan" ]] || cx_settings+=("CX_LIBVULKAN=$cx_libvulkan")
  [[ -z "${VK_DRIVER_FILES:-}" ]] || cx_settings+=("VK_DRIVER_FILES=$VK_DRIVER_FILES")
  [[ -z "${VK_ICD_FILENAMES:-}" ]] || cx_settings+=("VK_ICD_FILENAMES=$VK_ICD_FILENAMES")
  [[ -z "${SDL_VULKAN_LIBRARY:-}" ]] || cx_settings+=("SDL_VULKAN_LIBRARY=$SDL_VULKAN_LIBRARY")
  [[ -z "${MACRDNA_SOCKET:-}" ]] || cx_settings+=("MACRDNA_SOCKET=$MACRDNA_SOCKET")
  [[ -z "${DXVK_HUD:-}" ]] || cx_settings+=("DXVK_HUD=$DXVK_HUD")
  cx_env_str=""
  for cx_setting in "${cx_settings[@]}"; do
    cx_env_str="${cx_env_str:+$cx_env_str }$(cx_env_quote "$cx_setting")"
  done
  cx_env_str="$cx_env_str${CX_ENV:+ $CX_ENV}"
  cx_args=()
  [[ -z "$cx_bottle" ]] || cx_args+=(--bottle "$cx_bottle")
  [[ -z "${WINEDLLOVERRIDES:-}" ]] || cx_args+=(--dll "$WINEDLLOVERRIDES")
  cx_args+=(--env "$cx_env_str")
  exec "$wine_bin" ${cx_args[@]+"${cx_args[@]}"} -- "$@"
fi
# Standard Wine finds the staged universal Khronos loader ahead of an arm64-only copy in
# /opt/homebrew/lib. Under SIP the dynamic loader drops DYLD_* variables when it starts a
# #!/bin/sh or #!/usr/bin/env script, so with --wine / MACRDNA_WINE_BIN point to the Mach-O
# wine or wine64 binary itself, not a wrapper script, to keep DYLD_FALLBACK_LIBRARY_PATH.
if [[ -f "$LIB_ROOT/libvulkan.1.dylib" ]]; then
  export DYLD_FALLBACK_LIBRARY_PATH="$LIB_ROOT${DYLD_FALLBACK_LIBRARY_PATH:+:$DYLD_FALLBACK_LIBRARY_PATH}"
fi
exec "$wine_bin" "$@"
WEOF
chmod +x "$launcher_tmp"
mv -f "$launcher_tmp" "$DEST/macrdna-wine"

bench_bin_tmp="$DEST/bench_micro.tmp"
tmp_paths+=("$bench_bin_tmp")
cp -f "$vk_build_tmp/bench_micro" "$bench_bin_tmp"
chmod 755 "$bench_bin_tmp"
mv -f "$bench_bin_tmp" "$DEST/bench_micro"

step "Installing gaming bench harness into $BENCH_ROOT"
bench_dir_tmp="$PREFIX/apps/$APP/bench.tmp"
tmp_paths+=("$bench_dir_tmp")
rm -rf "$bench_dir_tmp"
cp -R "$vk_build_tmp/bench" "$bench_dir_tmp"
rm -rf "$BENCH_ROOT"
mv -f "$bench_dir_tmp" "$BENCH_ROOT"

step "Gaming recipe installed"
note "launcher:   $DEST/macrdna-wine"
note "microbench: $DEST/bench_micro"
note "bench:      $BENCH_ROOT"
note "dlls:       $DLL_ROOT/{dxvk,vkd3d-proton}"
if (( build_vulkan_loader )); then note "vulkan:     $LIB_ROOT/libvulkan.1.dylib (arm64 x86_64)"; fi
note "radv arches: $arch_info"
