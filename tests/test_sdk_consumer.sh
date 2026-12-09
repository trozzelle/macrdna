#!/usr/bin/env bash
#
# tests/test_sdk_consumer.sh — verify relocatable SDK prefix staging, otool -L
# hygiene, pkg-config compilation/linking, and CMake find_package(macrdna)
# after physically moving the prefix to a brand-new directory.

set -euo pipefail
export PATH="$PATH:${HOMEBREW_PREFIX:+$HOMEBREW_PREFIX/bin:}/opt/homebrew/bin:/usr/local/bin"

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

TMP="$(mktemp -d "${TMPDIR:-/tmp}/macrdna-sdk-test.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

STAGE_A="$TMP/stage-a"
STAGE_B="$TMP/relocated-prefix"

echo "==> Staging existing build artifacts into $STAGE_A"
bash "$ROOT/scripts/install-prefix.sh" --prefix "$STAGE_A" --stage-existing --no-symlink --no-hip --no-radv --no-hsa

echo "==> Moving prefix $STAGE_A -> $STAGE_B (proving relocatability)"
mv "$STAGE_A" "$STAGE_B"

echo "==> Verifying otool -L hygiene under $STAGE_B"
for f in "$STAGE_B/lib/"*.dylib "$STAGE_B/bin/"* "$STAGE_B/libexec/macrdna/"*; do
  [[ -f "$f" && ! -L "$f" ]] || continue
  file "$f" | grep -q "Mach-O" || continue
  if otool -L "$f" | grep -qF "$ROOT"; then
    echo "FAIL: $f references build tree $ROOT" >&2
    exit 1
  fi
  if otool -L "$f" | grep -qF "$STAGE_A"; then
    echo "FAIL: $f references pre-relocation path $STAGE_A" >&2
    exit 1
  fi
done

echo "==> Verifying Mach-O header pad accommodates Homebrew-length install_name relocation"
HEADERPAD_DIR="$TMP/headerpad-check"
mkdir -p "$HEADERPAD_DIR"
for f in "$STAGE_B/lib/"*.dylib "$ROOT/build/hsa/libhsa-runtime64.0.1.0.dylib"; do
  [[ -f "$f" && ! -L "$f" ]] || continue
  base="$(basename "$f")"
  cp "$f" "$HEADERPAD_DIR/$base"
  chmod u+w "$HEADERPAD_DIR/$base"
  install_name_tool -id "/opt/homebrew/opt/macrdna/libexec/lib/$base" "$HEADERPAD_DIR/$base" 2>/dev/null
done
for f in "$STAGE_B/bin/"* "$STAGE_B/libexec/macrdna/"*; do
  [[ -f "$f" && ! -L "$f" ]] || continue
  file "$f" | grep -q "Mach-O" || continue
  base="$(basename "$f")"
  cp "$f" "$HEADERPAD_DIR/$base"
  chmod u+w "$HEADERPAD_DIR/$base"
  install_name_tool -add_rpath "/opt/homebrew/opt/macrdna/libexec/lib" "$HEADERPAD_DIR/$base" 2>/dev/null
done

echo "==> Verifying zero 'cinder' refs in staged SDK metadata/headers"
if rg -i '\bcinder\b' "$STAGE_B/include/macrdna" "$STAGE_B/lib/pkgconfig" "$STAGE_B/lib/cmake" >/dev/null 2>&1; then
  echo "FAIL: found leftover cinder reference in staged SDK" >&2
  exit 1
fi

echo "==> Compiling & linking C consumer via pkg-config (macrdna-metal + macrdna-drm)"
export PKG_CONFIG_PATH="$STAGE_B/lib/pkgconfig"
cat > "$TMP/consumer_pc.c" <<'EOF'
#include <macrdna/metal.h>
#include <macrdna/wire.h>
#include <mlg_drm.h>
#include <stdio.h>

int main(void)
{
	macrdna_metal_ctx_t *ctx = NULL;
	struct macrdna_metal_device_info info;
	if (macrdna_metal_ctx_create(&ctx) != 0 || !ctx)
		return 1;
	int rc = macrdna_metal_get_device_info(ctx, &info);
	macrdna_metal_ctx_destroy(ctx);
	printf("pkg-config consumer OK: device=%s rc=%d magic=0x%x\n",
	       info.name, rc, (unsigned)MACRDNA_WIRE_MAGIC);
	return rc == 0 ? 0 : 1;
}
EOF

# shellcheck disable=SC2046
clang -std=gnu11 -Wall -Wextra -Werror "$TMP/consumer_pc.c" \
  $(pkg-config --cflags --libs macrdna-metal macrdna-drm) \
  -o "$TMP/consumer_pc"
"$TMP/consumer_pc"

if command -v cmake >/dev/null 2>&1; then
  echo "==> Configuring, building, and running CMake consumer via find_package(macrdna)"
  mkdir -p "$TMP/cmake-app/build"
  cat > "$TMP/cmake-app/CMakeLists.txt" <<'EOF'
cmake_minimum_required(VERSION 3.20)
project(macrdna_consumer LANGUAGES C)
find_package(macrdna REQUIRED)
add_executable(consumer main.c)
target_link_libraries(consumer PRIVATE macrdna::metal macrdna::drm)
EOF
  cp "$TMP/consumer_pc.c" "$TMP/cmake-app/main.c"
  cmake -S "$TMP/cmake-app" -B "$TMP/cmake-app/build" -DCMAKE_PREFIX_PATH="$STAGE_B" >/dev/null
  cmake --build "$TMP/cmake-app/build" >/dev/null
  "$TMP/cmake-app/build/consumer"

  echo "==> Verifying symlinked macrdnaConfig.cmake (REALPATH resolution)"
  mkdir -p "$TMP/sys-cmake/lib/cmake/macrdna" "$TMP/cmake-symlink-app/build"
  ln -sf "$STAGE_B/lib/cmake/macrdna/macrdnaConfig.cmake" \
    "$TMP/sys-cmake/lib/cmake/macrdna/macrdnaConfig.cmake"
  cp "$TMP/cmake-app/CMakeLists.txt" "$TMP/cmake-app/main.c" "$TMP/cmake-symlink-app/"
  cmake -S "$TMP/cmake-symlink-app" -B "$TMP/cmake-symlink-app/build" \
    -DCMAKE_PREFIX_PATH="$TMP/sys-cmake" >/dev/null
  cmake --build "$TMP/cmake-symlink-app/build" >/dev/null
  "$TMP/cmake-symlink-app/build/consumer"
fi

echo "==> Verifying <macrdna/discover.h> C consumer against relocated prefix"
cat > "$TMP/consumer_discover.c" <<'EOF'
#include <macrdna/discover.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
	assert(argc == 2);
	struct macrdna_discovery d;
	assert(macrdna_discover(&d) == 0);
	assert(d.source == MACRDNA_DISCOVER_ENV);
	assert(strcmp(d.prefix, argv[1]) == 0);
	assert(strstr(d.metal_lib, "/lib/libmacrdna_metal.dylib") != NULL);
	printf("discover.h consumer OK: prefix=%s version=%s\n", d.prefix, d.version);
	return 0;
}
EOF
clang -std=c11 -Wall -Wextra -Werror -I"$STAGE_B/include" \
  "$TMP/consumer_discover.c" -o "$TMP/consumer_discover"
MACRDNA_HOME="$STAGE_B" "$TMP/consumer_discover" "$STAGE_B"

echo "==> Verifying macrdna_discover.py parity (env + sdk.json + ctypes load_metal)"
python3 - "$STAGE_B" "$TMP" <<'PY'
import importlib.util
import json
import os
import subprocess
import sys

stage_b, tmp = sys.argv[1], sys.argv[2]
script = os.path.join(stage_b, "share/macrdna/python/macrdna_discover.py")
assert os.path.isfile(script), f"missing {script}"

# 1. CLI --json via MACRDNA_HOME
env = dict(os.environ, MACRDNA_HOME=stage_b)
out = subprocess.check_output([sys.executable, script, "--json"], env=env, text=True)
data = json.loads(out)
assert data["found"] is True
assert data["source"] == "env"
assert data["prefix"] == stage_b
assert data["libs"]["metal"] == os.path.join(stage_b, "lib/libmacrdna_metal.dylib")

# 2. Module API via temporary sdk.json (without env) + symlink skip
spec = importlib.util.spec_from_file_location("macrdna_discover", script)
mod = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = mod
spec.loader.exec_module(mod)

sdk_json = os.path.join(tmp, "sdk.json")
with open(sdk_json, "w", encoding="utf-8") as f:
    json.dump({"schema_version": 1, "version": "0.2.0-test", "prefix": stage_b, "socket": "/tmp/test.sock"}, f)

inst = mod.discover(user_config=sdk_json, system_config="", search_prefixes=[], ignore_env=True)
assert inst is not None
assert inst.source == "user_config"
assert inst.prefix == stage_b
assert inst.socket_path == "/tmp/test.sock"
assert inst.version == "0.2.0-test"
assert inst.metal_lib == os.path.join(stage_b, "lib/libmacrdna_metal.dylib")

sym_json = os.path.join(tmp, "sdk_symlink.json")
os.symlink(sdk_json, sym_json)
assert mod.discover(user_config=sym_json, system_config="", search_prefixes=[], ignore_env=True) is None

lib = mod.load_metal(inst)
assert lib is not None
print("macrdna_discover.py OK:", inst.prefix)
PY

echo "==> Verifying staged ROCM_PATH/lib relative symlinks"
if [[ -d "$ROOT/build/rocm-sysroot/opt/rocm-7.0.0" && -e "$ROOT/build/hip/libamdhip64.dylib" ]]; then
  STAGE_ROCM="$TMP/stage-rocm"
  bash "$ROOT/scripts/install-prefix.sh" --prefix "$STAGE_ROCM" --stage-existing --no-symlink --no-radv
  ROCM_ROOT="$STAGE_ROCM/share/macrdna/rocm-sysroot/opt/rocm-7.0.0"
  [[ -L "$ROCM_ROOT/bin/hipcc" && -x "$ROCM_ROOT/bin/hipcc" ]] || {
    echo "FAIL: broken $ROCM_ROOT/bin/hipcc" >&2; exit 1; }
  [[ -L "$ROCM_ROOT/lib/libamdhip64.dylib" && -f "$ROCM_ROOT/lib/libamdhip64.dylib" ]] || {
    echo "FAIL: broken $ROCM_ROOT/lib/libamdhip64.dylib" >&2; exit 1; }
  [[ -L "$ROCM_ROOT/lib/libamdhip64.7.dylib" && -f "$ROCM_ROOT/lib/libamdhip64.7.dylib" ]] || {
    echo "FAIL: broken $ROCM_ROOT/lib/libamdhip64.7.dylib" >&2; exit 1; }
  if [[ -e "$STAGE_ROCM/lib/libhsa-runtime64.dylib" ]]; then
    [[ -L "$ROCM_ROOT/lib/libhsa-runtime64.dylib" && -f "$ROCM_ROOT/lib/libhsa-runtime64.dylib" ]] || {
      echo "FAIL: broken $ROCM_ROOT/lib/libhsa-runtime64.dylib" >&2; exit 1; }
    [[ -L "$ROCM_ROOT/lib/libhsa-runtime64.1.dylib" && -f "$ROCM_ROOT/lib/libhsa-runtime64.1.dylib" ]] || {
      echo "FAIL: broken $ROCM_ROOT/lib/libhsa-runtime64.1.dylib" >&2; exit 1; }
  fi
fi

# Always exercise the standalone mock-root path too so local runs verify the exact CI path.
MOCK_ROOT="$TMP/mock-root"
MOCK_PREFIX="$TMP/mock-prefix"
mkdir -p "$MOCK_ROOT/scripts" "$MOCK_ROOT/build/hip" "$MOCK_ROOT/build/hsa" \
         "$MOCK_ROOT/build/radv/install/lib" \
         "$MOCK_ROOT/build/rocm-sysroot/opt/rocm-7.0.0/include" \
         "$MOCK_ROOT/packaging/cmake"
cp "$ROOT/scripts/install-prefix.sh" "$MOCK_ROOT/scripts/install-prefix.sh"
cp "$ROOT/packaging/cmake/macrdnaConfig.cmake.in" "$MOCK_ROOT/packaging/cmake/macrdnaConfig.cmake.in"
cc -dynamiclib -install_name @rpath/libamdhip64.dylib -x c /dev/null -o "$MOCK_ROOT/build/hip/libamdhip64.dylib"
cc -dynamiclib -install_name @rpath/libhsa-runtime64.1.dylib -x c /dev/null -o "$MOCK_ROOT/build/hsa/libhsa-runtime64.0.1.0.dylib"
# Universal (arm64 + x86_64) stub verifies fat Mach-O otool -L parsing in install-prefix.sh
cc -arch arm64 -dynamiclib -install_name @rpath/libvulkan_radeon.dylib -x c /dev/null -o "$TMP/vk_arm64.dylib"
cc -arch x86_64 -dynamiclib -install_name @rpath/libvulkan_radeon.dylib -x c /dev/null -o "$TMP/vk_x86_64.dylib"
lipo -create "$TMP/vk_arm64.dylib" "$TMP/vk_x86_64.dylib" -output "$MOCK_ROOT/build/radv/install/lib/libvulkan_radeon.dylib"
mkdir -p "$MOCK_PREFIX/bin"
printf '#!/bin/sh\n' > "$MOCK_PREFIX/bin/macrdna-hipcc"
chmod +x "$MOCK_PREFIX/bin/macrdna-hipcc"
bash "$MOCK_ROOT/scripts/install-prefix.sh" \
  --prefix "$MOCK_PREFIX" \
  --stage-existing \
  --only-extra hip,hsa,radv \
  --no-symlink \
  --version 0.2.0-test
ROCM_ROOT="$MOCK_PREFIX/share/macrdna/rocm-sysroot/opt/rocm-7.0.0"
[[ -L "$ROCM_ROOT/bin/hipcc" && -x "$ROCM_ROOT/bin/hipcc" ]] || {
  echo "FAIL: broken mock $ROCM_ROOT/bin/hipcc" >&2; exit 1; }
[[ -L "$ROCM_ROOT/lib/libamdhip64.dylib" && -f "$ROCM_ROOT/lib/libamdhip64.dylib" ]] || {
  echo "FAIL: broken mock $ROCM_ROOT/lib/libamdhip64.dylib" >&2; exit 1; }
[[ -L "$ROCM_ROOT/lib/libamdhip64.7.dylib" && -f "$ROCM_ROOT/lib/libamdhip64.7.dylib" ]] || {
  echo "FAIL: broken mock $ROCM_ROOT/lib/libamdhip64.7.dylib" >&2; exit 1; }
[[ -L "$ROCM_ROOT/lib/libhsa-runtime64.dylib" && -f "$ROCM_ROOT/lib/libhsa-runtime64.dylib" ]] || {
  echo "FAIL: broken mock $ROCM_ROOT/lib/libhsa-runtime64.dylib" >&2; exit 1; }
[[ -L "$ROCM_ROOT/lib/libhsa-runtime64.1.dylib" && -f "$ROCM_ROOT/lib/libhsa-runtime64.1.dylib" ]] || {
  echo "FAIL: broken mock $ROCM_ROOT/lib/libhsa-runtime64.1.dylib" >&2; exit 1; }

echo "ALL SDK CONSUMER TESTS PASSED"
