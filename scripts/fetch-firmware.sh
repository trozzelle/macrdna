#!/usr/bin/env bash
#
# scripts/fetch-firmware.sh — fetch pinned linux-firmware for amdgpu.
#
# Usage: scripts/fetch-firmware.sh [--locked|--all] [--check] [--out <dir>]
#   --locked   fetch and verify the locked firmware set (default)
#   --all      also fetch the whole amdgpu/ directory at the pinned commit
#   --check    verify what is present, no network (with --locked)
#   --out DIR  output directory (default: build/firmware)
#
# Delegates to third_party/mac_linuxgpu/scripts/fetch-firmware.sh without
# modifying it. $OUT/amdgpu/ ends up holding the firmware .bin files plus
# WHENCE and LICENSE.amdgpu.

set -euo pipefail
cd "$(dirname "$0")/.."
ROOT="$(pwd)"
MLG="$ROOT/third_party/mac_linuxgpu"

mode=locked
check=0
OUT="build/firmware"
while (( $# )); do
  case "$1" in
    --locked) mode=locked ;;
    --all) mode=all ;;
    --check) check=1 ;;
    --out)
      [[ $# -ge 2 ]] || { echo "fetch-firmware: --out needs a directory" >&2; exit 2; }
      OUT="$2"; shift ;;
    -h|--help) sed -n '2,/^$/p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "fetch-firmware: unknown argument: $1 (see --help)" >&2; exit 2 ;;
  esac
  shift
done
[[ "$OUT" = /* ]] || OUT="$ROOT/$OUT"

if (( check )) && [[ "$mode" == all ]]; then
  echo "fetch-firmware: --check cannot be combined with --all" >&2
  exit 2
fi

bash "$ROOT/scripts/fetch-mac-linuxgpu.sh"
FW="$MLG/scripts/fetch-firmware.sh"
[[ -f "$FW" ]] || { echo "fetch-firmware: missing $FW" >&2; exit 1; }

if (( check )); then
  FIRMWARE_OUT="$OUT" bash "$FW" --check
  exit 0
fi

if [[ "$mode" == locked ]]; then
  FIRMWARE_OUT="$OUT" bash "$FW"
  exit 0
fi

FIRMWARE_OUT="$OUT" bash "$FW" --all
full="$OUT/full/amdgpu"
[[ -d "$full" ]] || { echo "fetch-firmware: missing $full after --all" >&2; exit 1; }
mkdir -p "$OUT/amdgpu"
cp -p "$full"/* "$OUT/amdgpu/"
for f in WHENCE LICENSE.amdgpu; do
  [[ -f "$OUT/amdgpu/$f" ]] || { echo "fetch-firmware: $f missing in $OUT/amdgpu" >&2; exit 1; }
done
echo "    amdgpu firmware directory: $OUT/amdgpu ($(find "$OUT/amdgpu" -type f -name '*.bin' | wc -l | tr -d ' ') .bin files)"
