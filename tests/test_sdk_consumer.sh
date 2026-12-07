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
fi

echo "ALL SDK CONSUMER TESTS PASSED"
