#!/usr/bin/env bash
#
# scripts/stage-mac-linuxgpu.sh — clone unmodified third_party/mac_linuxgpu into
# build/mac_linuxgpu-src via APFS copy-on-write and apply patches/mac_linuxgpu/*.patch.
#
# Leaves third_party/mac_linuxgpu untouched (git status stays clean). Preserves
# build-macrdna/ across patch updates and touches every newly or previously patched
# source file so incremental rebuilds stay fast and never keep stale objects.

set -euo pipefail

cd "$(dirname "$0")/.."
ROOT="$(pwd)"

UPSTREAM_DIR="${1:-$ROOT/third_party/mac_linuxgpu}"
STAGE_DIR="${2:-$ROOT/build/mac_linuxgpu-src}"
PATCH_DIR="${3:-$ROOT/patches/mac_linuxgpu}"
UPSTREAM_DIR="${UPSTREAM_DIR%/}"
STAGE_DIR="${STAGE_DIR%/}"
PATCH_DIR="${PATCH_DIR%/}"

die() { printf 'stage-mac-linuxgpu: error: %s\n' "$*" >&2; exit 1; }

[[ -f "$UPSTREAM_DIR/Makefile" ]] || die "missing upstream tree at $UPSTREAM_DIR"
[[ -d "$UPSTREAM_DIR/third_party/linux/drivers/gpu/drm/amd" ]] ||
  die "upstream Linux sources not bootstrapped under $UPSTREAM_DIR"

PATCHES=()
if [[ -d "$PATCH_DIR" ]]; then
  while IFS= read -r p; do
    [[ -n "$p" ]] && PATCHES+=("$p")
  done < <(LC_ALL=C find "$PATCH_DIR" -maxdepth 1 -type f -name '*.patch' | LC_ALL=C sort)
fi

UPSTREAM_HEAD="no-git"
if [[ -e "$UPSTREAM_DIR/.git" ]]; then
  UPSTREAM_HEAD="$(git -C "$UPSTREAM_DIR" rev-parse HEAD 2>/dev/null || echo no-git)"
fi

STAMP_DATA="$(
  printf 'upstream=%s\n' "$UPSTREAM_HEAD"
  for p in ${PATCHES[@]+"${PATCHES[@]}"}; do
    printf 'patch=%s\n' "$(basename "$p")"
    shasum -a 256 "$p" | awk '{print $1}'
  done
)"
STAMP="$(printf '%s\n' "$STAMP_DATA" | shasum -a 256 | awk '{print $1}')"

if [[ -f "$STAGE_DIR/.patch-stamp" ]] && [[ "$(cat "$STAGE_DIR/.patch-stamp")" == "$STAMP" ]]; then
  exit 0
fi

mkdir -p "$(dirname "$STAGE_DIR")"
TMP_STAGE="${STAGE_DIR}.tmp.$$"
OLD_PATCHED=""

cleanup() {
  if [[ -d "$TMP_STAGE/build-macrdna" && -d "$STAGE_DIR" && ! -d "$STAGE_DIR/build-macrdna" ]]; then
    mv "$TMP_STAGE/build-macrdna" "$STAGE_DIR/build-macrdna" 2>/dev/null || true
  fi
  rm -rf "$TMP_STAGE"
}
trap cleanup EXIT

if [[ -f "$STAGE_DIR/.patched-files" ]]; then
  OLD_PATCHED="$(cat "$STAGE_DIR/.patched-files")"
fi

if ! cp -cRp "$UPSTREAM_DIR" "$TMP_STAGE" 2>/dev/null; then
  rm -rf "$TMP_STAGE"
  cp -Rp "$UPSTREAM_DIR" "$TMP_STAGE"
fi

rm -rf "$TMP_STAGE/.git" "$TMP_STAGE/build-macrdna"

# Upstream third_party/mac_linuxgpu has already been bootstrapped; suppress
# mac_linuxgpu/Makefile's automatic git-submodule bootstrap check inside the
# .git-free APFS clone.
mkdir -p "$TMP_STAGE/build/setup"
: > "$TMP_STAGE/build/setup/bootstrap-.mk"

NEW_PATCHED_FILE="$TMP_STAGE/.patched-files"
: > "$NEW_PATCHED_FILE"

for p in ${PATCHES[@]+"${PATCHES[@]}"}; do
  printf 'stage-mac-linuxgpu: applying %s\n' "$(basename "$p")"
  patch -d "$TMP_STAGE" -p1 --forward --batch --reject-file=- < "$p"
  awk '/^\+\+\+ /{sub(/^\+\+\+ [^\/\t]+\//, ""); sub(/\t.*$/, ""); if ($0 != "dev/null" && $0 != "/dev/null" && NF) print}' "$p" >> "$NEW_PATCHED_FILE"
done

# Touch any file whose patched state changed (added, edited, or reverted) so make
# always recompiles affected objects when reusing build-macrdna/.
{
  printf '%s\n' "$OLD_PATCHED"
  cat "$NEW_PATCHED_FILE"
} | awk 'NF && !seen[$0]++' | while IFS= read -r rel; do
  if [[ -f "$TMP_STAGE/$rel" ]]; then
    touch "$TMP_STAGE/$rel"
  fi
done

# Move the incremental build cache only after every patch and touch succeeds so a
# failing patch leaves $STAGE_DIR/build-macrdna untouched.
if [[ -d "$STAGE_DIR/build-macrdna" ]]; then
  mv "$STAGE_DIR/build-macrdna" "$TMP_STAGE/build-macrdna"
fi

printf '%s\n' "$STAMP" > "$TMP_STAGE/.patch-stamp"

if [[ -d "$STAGE_DIR" ]]; then
  OLD_STAGE="${STAGE_DIR}.old.$$"
  mv "$STAGE_DIR" "$OLD_STAGE"
  mv "$TMP_STAGE" "$STAGE_DIR"
  rm -rf "$OLD_STAGE"
else
  mv "$TMP_STAGE" "$STAGE_DIR"
fi

trap - EXIT
printf 'stage-mac-linuxgpu: staged %s (%d patch(es))\n' "$STAGE_DIR" "${#PATCHES[@]}"
