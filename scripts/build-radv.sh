#!/usr/bin/env bash
#
# scripts/build-radv.sh — build Mesa 26.2.4 RADV Vulkan ICD for macOS (arm64)
# backed by Macrdna's zero-SIP libmlg_drm / libdrm_mlg over macrdnad.
#
# Reuses third_party/mac_linuxgpu's pinned sparse Mesa checkout and 4 Apple
# Silicon patches without modifying mac_linuxgpu, and installs a relocatable
# Vulkan ICD into build/radv/install.

set -euo pipefail
# Homebrew tools are found for non-interactive shells, but append them so a
# user's virtualenv or custom toolchain earlier on PATH still wins.
export PATH="$PATH:${HOMEBREW_PREFIX:+$HOMEBREW_PREFIX/bin:}/opt/homebrew/bin:/usr/local/bin"

MACOS_MIN_VERSION="${MACOS_MIN_VERSION:-${MACOSX_DEPLOYMENT_TARGET:-15.0}}"
[[ "$MACOS_MIN_VERSION" =~ ^[0-9]+(\.[0-9]+){0,2}$ ]] || {
  echo "build-radv: invalid MACOS_MIN_VERSION: $MACOS_MIN_VERSION" >&2
  exit 2
}
export MACOS_MIN_VERSION
export MACOSX_DEPLOYMENT_TARGET="$MACOS_MIN_VERSION"

cd "$(dirname "$0")/.."
ROOT="$(pwd)"
MLG="$ROOT/third_party/mac_linuxgpu"

buildtype=release
reconfigure=0
universal=0
for arg in "$@"; do
  case "$arg" in
    --debug) buildtype=debug ;;
    --reconfigure) reconfigure=1 ;;
    --universal) universal=1 ;;
    -h|--help)
      echo "Usage: $0 [--debug] [--reconfigure] [--universal]"
      exit 0
      ;;
    *)
      echo "build-radv: unknown argument: $arg" >&2
      exit 2
      ;;
  esac
done

step() { printf '\n==> %s\n' "$*"; }
die() { printf '\nbuild-radv: error: %s\n' "$*" >&2; exit 1; }

# Mach-O load-command helper. Paths may contain spaces, so only the trailing
# " (offset N)" annotation is stripped.
macho_rpaths() {
  otool -l "$1" | awk '
    /cmd LC_RPATH/ { f = 1; next }
    f && /^[[:space:]]*path / {
      sub(/^[[:space:]]*path /, "")
      sub(/ \(offset [0-9]+\)$/, "")
      print
      f = 0
    }'
}

OUT="$ROOT/build/radv"
BUILD="$OUT/build"
PREFIX="$OUT/install"
LIBDRM="$ROOT/build/libdrm-mlg"

for tool in meson ninja pkg-config glslangValidator; do
  command -v "$tool" >/dev/null || die "$tool not found (brew install meson ninja pkg-config glslang)"
done

bash "$ROOT/scripts/fetch-mac-linuxgpu.sh"

step "Mesa 26.2.4 sparse checkout + Apple Silicon patches"
bash "$MLG/scripts/bootstrap.sh" --mesa-only

MAKO_VERSION="1.4.3"
MARKUPSAFE_VERSION="3.0.4"
PYYAML_VERSION="6.0.4"
PACKAGING_VERSION="26.4"

find_python310() {
  local cand
  for cand in \
    python3.16 python3.15 python3.14 python3.13 python3.12 python3.11 python3.10 \
    /opt/homebrew/opt/python@3/bin/python3 \
    /usr/local/opt/python@3/bin/python3 \
    python3; do
    if command -v "$cand" >/dev/null 2>&1; then
      if "$cand" -c 'import sys; sys.exit(0 if sys.version_info >= (3, 10) else 1)' 2>/dev/null; then
        command -v "$cand"
        return 0
      fi
    fi
  done
  return 1
}

venv_matches_pins() {
  local py="$1"
  [[ -x "$py" ]] || return 1
  "$py" - "$MAKO_VERSION" "$MARKUPSAFE_VERSION" "$PYYAML_VERSION" "$PACKAGING_VERSION" <<'PYEOF' 2>/dev/null
import importlib.metadata as md
import sys

if sys.version_info < (3, 10):
    sys.exit(1)

import mako, markupsafe, yaml, packaging

want = {
    "Mako": sys.argv[1],
    "MarkupSafe": sys.argv[2],
    "PyYAML": sys.argv[3],
    "packaging": sys.argv[4],
}
for pkg, ver in want.items():
    if md.version(pkg) != ver:
        sys.exit(1)
PYEOF
}

step "Python generators environment (mako, PyYAML, packaging)"
base_python="$(find_python310)" || die "Python >= 3.10 not found (brew install python)"
python="$base_python"
if ! "$base_python" -c 'import mako, markupsafe, yaml, packaging' 2>/dev/null; then
  if ! venv_matches_pins "$OUT/venv/bin/python"; then
    echo "    creating $OUT/venv with Mako==$MAKO_VERSION, MarkupSafe==$MARKUPSAFE_VERSION, PyYAML==$PYYAML_VERSION, packaging==$PACKAGING_VERSION"
    mkdir -p "$OUT"
    rm -rf "$OUT/venv"
    trap 'rm -rf "$OUT/venv"' EXIT
    "$base_python" -m venv "$OUT/venv"
    "$OUT/venv/bin/pip" install --quiet --no-deps \
      "Mako==$MAKO_VERSION" \
      "MarkupSafe==$MARKUPSAFE_VERSION" \
      "PyYAML==$PYYAML_VERSION" \
      "packaging==$PACKAGING_VERSION"
    venv_matches_pins "$OUT/venv/bin/python" || die "pinned Python generators check failed in $OUT/venv"
    trap - EXIT
  fi
  python="$OUT/venv/bin/python"
  export PATH="$OUT/venv/bin:$PATH"
fi
echo "    $("$python" -c 'import sys, mako, yaml; print("python", sys.version.split()[0], "mako", mako.__version__, "PyYAML", yaml.__version__)')"

step "Staging isolated Mesa source tree (build/radv/mesa-src + patches/mesa)"
MESA_SRC="$OUT/mesa-src"
PATCH_STAMP="$OUT/.mesa-patches.sha256"
# The stamp covers everything the staged tree is made of: the pinned
# mac_linuxgpu checkout, its Mesa checkout and the Apple Silicon patches it
# applies in place (which do not move that checkout's HEAD), and macrdna's own
# patches.
want_stamp="$(
  {
    git -C "$MLG" rev-parse HEAD 2>/dev/null || echo no-git
    git -C "$MLG/third_party/mesa" rev-parse HEAD 2>/dev/null || echo no-git
    for p in "$MLG"/patches/mesa/*.patch "$ROOT"/patches/mesa/*.patch; do
      [[ -f "$p" ]] || continue
      shasum -a 256 "$p"
    done
  } | shasum -a 256 | awk '{print $1}'
)"
cur_stamp="$(cat "$PATCH_STAMP" 2>/dev/null || true)"
if [[ ! -d "$MESA_SRC/src/amd/vulkan" || "$want_stamp" != "$cur_stamp" ]]; then
  rm -rf "$MESA_SRC"
  mkdir -p "$OUT"
  cp -c -R "$MLG/third_party/mesa" "$MESA_SRC" 2>/dev/null || {
    # A failed clone can leave a partial tree, and cp -R would then nest the
    # checkout inside it instead of replacing it.
    rm -rf "$MESA_SRC"
    cp -R "$MLG/third_party/mesa" "$MESA_SRC"
  }
  for p in "$ROOT"/patches/mesa/*.patch; do
    [[ -f "$p" ]] || continue
    echo "    applying $(basename "$p")"
    patch -d "$MESA_SRC" -p1 --batch --forward < "$p" >/dev/null
  done
  printf '%s\n' "$want_stamp" > "$PATCH_STAMP"
  # Force reconfigure when Mesa source path or patches change
  rm -rf "$BUILD" "$OUT/build-x86_64"
fi

step "Macrdna libdrm-mlg + Metal WSI + mirror core (zero-SIP macrdnad transport)"
make -s libdrm-mlg metal wsi-metal build/libmacrdna_mirror.a
MIRROR_LIB="$ROOT/build/libmacrdna_mirror.a"
[[ -f "$MIRROR_LIB" ]] || die "missing $MIRROR_LIB"
export PKG_CONFIG_PATH="$LIBDRM/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
echo "    libdrm $(pkg-config --modversion libdrm) from $(pkg-config --variable=prefix libdrm)"

zstd_opt="-Dzstd=disabled"
# Never reuse the pkg-config file of an earlier run: it describes whichever archive was found then.
rm -f "$OUT/pkgconfig/libzstd.pc"
for zprefix in "${HOMEBREW_PREFIX:-/opt/homebrew}/opt/zstd" "/opt/homebrew/opt/zstd" "/usr/local/opt/zstd"; do
  # The ICD is arm64, so an archive without an arm64 slice (an Intel Homebrew prefix) cannot be linked.
  if [[ -f "$zprefix/lib/libzstd.a" && -f "$zprefix/include/zstd.h" ]] &&
     lipo -archs "$zprefix/lib/libzstd.a" 2>/dev/null | grep -qw arm64; then
    mkdir -p "$OUT/pkgconfig"
    zver="$(sed -n 's/^Version:[[:space:]]*//p' "$zprefix/lib/pkgconfig/libzstd.pc" 2>/dev/null | head -n 1)"
    [[ -n "$zver" ]] || zver="1.5.0"
    # -load_hidden links the archive but keeps its symbols private to libvulkan_radeon.dylib, so
    # the ICD cannot interpose or collide with another zstd in the host process.
    cat > "$OUT/pkgconfig/libzstd.pc" <<ZEOF
prefix=$zprefix
includedir=\${prefix}/include
Name: libzstd
Description: static zstd for relocatable RADV shader cache
Version: $zver
Libs: -Wl,-load_hidden,$zprefix/lib/libzstd.a
Cflags: -I\${includedir}
ZEOF
    export PKG_CONFIG_PATH="$OUT/pkgconfig:$PKG_CONFIG_PATH"
    zstd_opt="-Dzstd=enabled"
    echo "    zstd $zver (static archive $zprefix/lib/libzstd.a)"
    break
  fi
done

step "Configuring Mesa RADV ($buildtype)"
min_flag="-mmacosx-version-min=$MACOS_MIN_VERSION"
# Disable ObjC selector stubs and link libobjc explicitly: on Xcode 16.x ld_prime,
# linker-synthesized _objc_msgSend$selector stubs under -undefined dynamic_lookup
# leave _objc_msgSend marked dynamically looked up instead of bound to libobjc.
mirror_inc="-I$ROOT/src"
c_args="['$min_flag', '$mirror_inc']"
objc_args="['$min_flag', '-fno-objc-msgsend-selector-stubs']"
link_args="['$min_flag', '-lobjc', '-Wl,-load_hidden,$MIRROR_LIB']"
options=(
  --buildtype="$buildtype" --prefix="$PREFIX" --libdir=lib
  -Dc_args="$c_args" -Dcpp_args="$min_flag" -Dobjc_args="$objc_args"
  -Dc_link_args="$link_args" -Dcpp_link_args="$link_args" -Dobjc_link_args="$link_args"
  -Dvulkan-drivers=amd -Dgallium-drivers= -Dplatforms=macos -Dllvm=disabled
  -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dglx=disabled -Degl=disabled
  -Dgbm=disabled -Dvulkan-layers= -Dtools= -Dvideo-codecs= -Dbuild-tests=false
  -Dvalgrind=disabled -Dlibunwind=disabled "$zstd_opt" -Dspirv-tools=disabled
)
if [[ -f "$BUILD/build.ninja" ]] && (( ! reconfigure )); then
  if ! grep -qF -- "$min_flag" "$BUILD/meson-private/cmd_line.txt" 2>/dev/null || \
     ! grep -qF -- "$mirror_inc" "$BUILD/meson-private/cmd_line.txt" 2>/dev/null || \
     ! grep -qE -- "^cpp_link_args = .*${MIRROR_LIB}" "$BUILD/meson-private/cmd_line.txt" 2>/dev/null || \
     ! grep -qF -- "-lobjc" "$BUILD/meson-private/cmd_line.txt" 2>/dev/null || \
     ! grep -qF -- "-fno-objc-msgsend-selector-stubs" "$BUILD/meson-private/cmd_line.txt" 2>/dev/null || \
     ! grep -qF -- "zstd = ${zstd_opt#-Dzstd=}" "$BUILD/meson-private/cmd_line.txt" 2>/dev/null; then
    reconfigure=1
  fi
fi
if [[ ! -f "$BUILD/build.ninja" ]]; then
  meson setup "$BUILD" "$MESA_SRC" "${options[@]}"
elif (( reconfigure )); then
  meson setup --reconfigure "$BUILD" "$MESA_SRC" "${options[@]}"
fi

step "Building libvulkan_radeon.dylib (arm64)"
ninja -C "$BUILD" src/amd/vulkan/libvulkan_radeon.dylib

BUILD_X86="$OUT/build-x86_64"
LIBDRM_X86="$ROOT/build/x86_64/libdrm-mlg"
if (( universal )); then
  step "Building Macrdna x86_64 client libraries (for Rosetta 2 Wine/CrossOver)"
  make -s libdrm-mlg-x86_64 metal-x86_64 wsi-metal-x86_64

  step "Configuring Mesa RADV (x86_64 cross-build, $buildtype)"
  CROSS_FILE="$OUT/meson-x86_64.ini"
  cat > "$CROSS_FILE" <<XEOF
[binaries]
c = ['clang', '-arch', 'x86_64']
cpp = ['clang++', '-arch', 'x86_64']
objc = ['clang', '-arch', 'x86_64']
ar = 'ar'
strip = 'strip'
pkg-config = 'pkg-config'

[host_machine]
system = 'darwin'
cpu_family = 'x86_64'
cpu = 'x86_64'
endian = 'little'
XEOF
  x86_options=(
    --buildtype="$buildtype" --prefix="$PREFIX" --libdir=lib
    --cross-file="$CROSS_FILE"
    -Dc_args="$c_args" -Dcpp_args="$min_flag" -Dobjc_args="$objc_args"
    -Dc_link_args="$link_args" -Dcpp_link_args="$link_args" -Dobjc_link_args="$link_args"
    -Dvulkan-drivers=amd -Dgallium-drivers= -Dplatforms=macos -Dllvm=disabled
    -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dglx=disabled -Degl=disabled
    -Dgbm=disabled -Dvulkan-layers= -Dtools= -Dvideo-codecs= -Dbuild-tests=false
    -Dvalgrind=disabled -Dlibunwind=disabled -Dzstd=disabled -Dspirv-tools=disabled
  )
  x86_reconfigure=$reconfigure
  if [[ -f "$BUILD_X86/build.ninja" ]] && (( ! x86_reconfigure )); then
    if ! grep -qF -- "$min_flag" "$BUILD_X86/meson-private/cmd_line.txt" 2>/dev/null || \
       ! grep -qF -- "$mirror_inc" "$BUILD_X86/meson-private/cmd_line.txt" 2>/dev/null || \
       ! grep -qE -- "^cpp_link_args = .*${MIRROR_LIB}" "$BUILD_X86/meson-private/cmd_line.txt" 2>/dev/null; then
      x86_reconfigure=1
    fi
  fi
  if [[ ! -f "$BUILD_X86/build.ninja" ]]; then
    PKG_CONFIG_PATH="$LIBDRM_X86/lib/pkgconfig" meson setup "$BUILD_X86" "$MESA_SRC" "${x86_options[@]}"
  elif (( x86_reconfigure )); then
    PKG_CONFIG_PATH="$LIBDRM_X86/lib/pkgconfig" meson setup --reconfigure "$BUILD_X86" "$MESA_SRC" "${x86_options[@]}"
  fi
  step "Building libvulkan_radeon.dylib (x86_64)"
  ninja -C "$BUILD_X86" src/amd/vulkan/libvulkan_radeon.dylib
fi

step "Installing relocatable Vulkan ICD into build/radv/install"
mkdir -p "$PREFIX/lib" "$PREFIX/share/vulkan/icd.d"

strip_and_set_rpath() {
  local target="$1"
  while IFS= read -r rpath; do
    [[ -n "$rpath" ]] || continue
    install_name_tool -delete_rpath "$rpath" "$target" 2>/dev/null || true
  done < <(macho_rpaths "$target")
  install_name_tool -add_rpath @loader_path "$target"
}

if (( universal )); then
  step "Combining arm64 + x86_64 slices into universal Mach-O dylibs (lipo)"
  install -m 755 "$BUILD/src/amd/vulkan/libvulkan_radeon.dylib" "$OUT/libvulkan_radeon.arm64.dylib"
  install -m 755 "$BUILD_X86/src/amd/vulkan/libvulkan_radeon.dylib" "$OUT/libvulkan_radeon.x86_64.dylib"
  strip_and_set_rpath "$OUT/libvulkan_radeon.arm64.dylib"
  strip_and_set_rpath "$OUT/libvulkan_radeon.x86_64.dylib"
  lipo -create "$OUT/libvulkan_radeon.arm64.dylib" "$OUT/libvulkan_radeon.x86_64.dylib" \
    -output "$PREFIX/lib/libvulkan_radeon.dylib"
  rm -f "$OUT/libvulkan_radeon.arm64.dylib" "$OUT/libvulkan_radeon.x86_64.dylib"
  lipo -create "$LIBDRM/lib/libdrm_mlg.dylib" "$LIBDRM_X86/lib/libdrm_mlg.dylib" \
    -output "$PREFIX/lib/libdrm_mlg.dylib"
  lipo -create "$LIBDRM/lib/libmlg_drm.dylib" "$LIBDRM_X86/lib/libmlg_drm.dylib" \
    -output "$PREFIX/lib/libmlg_drm.dylib"
  lipo -create "$ROOT/build/metal/libmacrdna_metal.dylib" "$ROOT/build/x86_64/metal/libmacrdna_metal.dylib" \
    -output "$PREFIX/lib/libmacrdna_metal.dylib"
  lipo -create "$ROOT/build/wsi-metal/libmacrdna_wsi_metal.dylib" "$ROOT/build/x86_64/wsi-metal/libmacrdna_wsi_metal.dylib" \
    -output "$PREFIX/lib/libmacrdna_wsi_metal.dylib"
else
  install -m 755 "$BUILD/src/amd/vulkan/libvulkan_radeon.dylib" "$PREFIX/lib/"
  install -m 755 "$LIBDRM/lib/libdrm_mlg.dylib" "$LIBDRM/lib/libmlg_drm.dylib" "$PREFIX/lib/"
  install -m 755 "$ROOT/build/metal/libmacrdna_metal.dylib" "$ROOT/build/wsi-metal/libmacrdna_wsi_metal.dylib" "$PREFIX/lib/"
  strip_and_set_rpath "$PREFIX/lib/libvulkan_radeon.dylib"
fi

lib="$PREFIX/lib/libvulkan_radeon.dylib"
# The presenter is linked with a build-tree rpath (../metal) beside its own
# @loader_path; only the sibling lookup belongs in the relocatable prefix.
wsi_lib="$PREFIX/lib/libmacrdna_wsi_metal.dylib"
wsi_rpaths="$(macho_rpaths "$wsi_lib")"
if grep -qxF '@loader_path/../metal' <<<"$wsi_rpaths"; then
  install_name_tool -delete_rpath @loader_path/../metal "$wsi_lib"
fi
for dylib in "$lib" "$PREFIX/lib/libdrm_mlg.dylib" "$PREFIX/lib/libmlg_drm.dylib" \
             "$PREFIX/lib/libmacrdna_metal.dylib" "$PREFIX/lib/libmacrdna_wsi_metal.dylib"; do
  codesign --force --sign - "$dylib" 2>/dev/null
done

api_version=$("$python" - "$BUILD/src/amd/vulkan" <<'PY'
import glob, json, sys
for path in glob.glob(sys.argv[1] + "/radeon_*icd*.json"):
    print(json.load(open(path))["ICD"]["api_version"]); break
else:
    print("1.4.335")
PY
)
cat > "$PREFIX/share/vulkan/icd.d/radeon_icd.json" <<EOF
{
    "ICD": {
        "api_version": "$api_version",
        "library_path": "../../../lib/libvulkan_radeon.dylib"
    },
    "file_format_version": "1.0.1"
}
EOF

step "Verifying symbols and dylib links"
verify_slice() {
  local slice_arch="$1"
  local u f
  u=$(nm -arch "$slice_arch" -mu "$lib" | grep 'dynamically looked up' | grep -v ' weak ' || true)
  [[ -z "$u" ]] || { echo "$u" >&2; die "libvulkan_radeon.dylib ($slice_arch) has unresolved symbols"; }
  f=$(otool -arch "$slice_arch" -L "$lib" | sed -n '3,$p' | sed -E 's/^[[:space:]]+//; s/ \(compatibility version .*$//' | \
    grep -v -e '^/usr/lib/' -e '^/System/' -e '^@rpath/libvulkan_radeon' -e '^@rpath/libdrm_mlg.dylib' || true)
  [[ -z "$f" ]] || { echo "$f" >&2; die "libvulkan_radeon.dylib ($slice_arch) links foreign libraries"; }
}
verify_slice arm64
if (( universal )); then
  verify_slice x86_64
  echo "    universal Mach-O verified: $(lipo -info "$lib")"
else
  echo "    every symbol resolves; links only Apple system frameworks and Macrdna libdrm_mlg"
fi
step "Macrdna RADV ICD ready"
echo "    $PREFIX/lib/libvulkan_radeon.dylib"
echo "    ICD: $PREFIX/share/vulkan/icd.d/radeon_icd.json (api $api_version)"
echo "    run: scripts/macrdna-radv.sh vulkaninfo --summary"
