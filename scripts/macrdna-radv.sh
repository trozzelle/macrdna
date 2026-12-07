#!/usr/bin/env bash
#
# scripts/macrdna-radv.sh — run a Vulkan application against Macrdna's zero-SIP
# RADV ICD (excluding MoltenVK) connected to macrdnad.

set -euo pipefail
export PATH="$PATH:${HOMEBREW_PREFIX:+$HOMEBREW_PREFIX/bin:}/opt/homebrew/bin:/usr/local/bin"

case "${1:-}" in -h|--help) echo "Usage: $0 <command> [args...]"; exit 0 ;; esac

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ICD="${MACRDNA_VULKAN_ICD:-$ROOT/build/radv/install/share/vulkan/icd.d/radeon_icd.json}"

if [[ ! -f "$ICD" ]]; then
  echo "macrdna-radv: RADV ICD not found at $ICD (run: make radv, or set MACRDNA_VULKAN_ICD)" >&2
  exit 1
fi

export VK_DRIVER_FILES="$ICD"
export VK_ICD_FILENAMES="$ICD"
export MACRDNA_SOCKET="${MACRDNA_SOCKET:-/tmp/macrdnad.sock}"

if [[ $# -eq 0 ]]; then
  echo "Usage: $0 <command> [args...]" >&2
  exit 2
fi

exec "$@"
