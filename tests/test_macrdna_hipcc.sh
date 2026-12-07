#!/usr/bin/env bash
#
# tests/test_macrdna_hipcc.sh — verify scripts/macrdna-hipcc.sh target-ISA
# resolution using mock clang and macrdna-stat stubs. No GPU, daemon or LLVM
# installation is required.

set -euo pipefail

cd "$(dirname "$0")/.."
HIPCC="$PWD/scripts/macrdna-hipcc.sh"

WORK="$(mktemp -d "${TMPDIR:-/tmp}/macrdna-hipcc-test.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

# Mock ROCm sysroot with just the files the driver checks for.
ROCM="$WORK/rocm"
mkdir -p "$ROCM/include/hip" "$ROCM/amdgcn/bitcode"
: > "$ROCM/include/hip/hip_runtime.h"
: > "$ROCM/amdgcn/bitcode/ocml.bc"

# Mock clang++ (records argv, one per line) and ld.lld.
BIN="$WORK/bin"
mkdir -p "$BIN"
cat > "$BIN/clang++" <<'MOCK'
#!/usr/bin/env bash
printf '%s\n' "$@" > "$MOCK_ARGS_OUT"
MOCK
printf '#!/bin/sh\nexit 0\n' > "$BIN/ld.lld"
chmod +x "$BIN/clang++" "$BIN/ld.lld"

# Mock macrdna-stat variants.
cat > "$WORK/stat-ok" <<'MOCK'
#!/usr/bin/env bash
[[ "${1:-}" == "--gfx-target" ]] || exit 2
echo gfx1201
MOCK
cat > "$WORK/stat-fail" <<'MOCK'
#!/usr/bin/env bash
echo "macrdna-stat: failed to query socket" >&2
exit 1
MOCK
chmod +x "$WORK/stat-ok" "$WORK/stat-fail"

ARGS_OUT="$WORK/args.out"
ERR_OUT="$WORK/err.out"
failures=0

# run_hipcc <env KEY=VAL ...> -- <hipcc args...>; sets RC, leaves argv in $ARGS_OUT.
run_hipcc() {
  local envs=()
  while [[ "$1" != "--" ]]; do envs+=("$1"); shift; done
  shift
  : > "$ARGS_OUT"
  RC=0
  env -u MACRDNA_OFFLOAD_ARCH -u MACRDNA_STAT_BIN \
    MACRDNA_CLANG="$BIN/clang++" MACRDNA_LLD_BIN="$BIN" \
    MACRDNA_ROCM_PATH="$ROCM" MOCK_ARGS_OUT="$ARGS_OUT" \
    PATH="/usr/bin:/bin" "${envs[@]}" \
    "$HIPCC" "$@" >/dev/null 2>"$ERR_OUT" || RC=$?
}

pass() { echo "ok   - $1"; }
fail() { echo "FAIL - $1" >&2; failures=$((failures + 1)); }

arch_flags() { grep -E '^--offload-arch' "$ARGS_OUT" || true; }

# 1. MACRDNA_OFFLOAD_ARCH wins, even over a working macrdna-stat.
run_hipcc MACRDNA_OFFLOAD_ARCH=gfx1100 MACRDNA_STAT_BIN="$WORK/stat-ok" -- --genco k.hip -o k.hsaco
if [[ $RC -eq 0 && "$(arch_flags)" == "--offload-arch=gfx1100" ]]; then
  pass "env MACRDNA_OFFLOAD_ARCH takes precedence"
else
  fail "env MACRDNA_OFFLOAD_ARCH takes precedence (rc=$RC, flags: $(arch_flags))"
fi

# 2. Live query through macrdna-stat --gfx-target.
run_hipcc MACRDNA_STAT_BIN="$WORK/stat-ok" -- --genco k.hip -o k.hsaco
if [[ $RC -eq 0 && "$(arch_flags)" == "--offload-arch=gfx1201" ]]; then
  pass "live macrdna-stat --gfx-target query"
else
  fail "live macrdna-stat --gfx-target query (rc=$RC, flags: $(arch_flags))"
fi

# 2b. --cuda-device-only is also a device compile.
run_hipcc MACRDNA_STAT_BIN="$WORK/stat-ok" -- -x hip --cuda-device-only k.hip -o k.o
if [[ $RC -eq 0 && "$(arch_flags)" == "--offload-arch=gfx1201" ]]; then
  pass "--cuda-device-only resolves ISA"
else
  fail "--cuda-device-only resolves ISA (rc=$RC, flags: $(arch_flags))"
fi

# 3. No env, no daemon: non-zero exit with guidance, clang never invoked.
run_hipcc MACRDNA_STAT_BIN="$WORK/stat-fail" -- --genco k.hip -o k.hsaco
if [[ $RC -ne 0 && ! -s "$ARGS_OUT" ]] &&
   grep -q -- '--offload-arch=<gfx' "$ERR_OUT" && grep -q 'macrdnad' "$ERR_OUT"; then
  pass "failure with guidance when ISA cannot be resolved"
else
  fail "failure with guidance when ISA cannot be resolved (rc=$RC, stderr: $(cat "$ERR_OUT"))"
fi

# 4a. Explicit --offload-arch=... passes through untouched, stat not consulted.
run_hipcc MACRDNA_OFFLOAD_ARCH=gfx1100 MACRDNA_STAT_BIN="$WORK/stat-ok" -- \
  --genco --offload-arch=gfx942 k.hip -o k.hsaco
if [[ $RC -eq 0 && "$(arch_flags)" == "--offload-arch=gfx942" ]]; then
  pass "explicit --offload-arch=<val> passthrough"
else
  fail "explicit --offload-arch=<val> passthrough (rc=$RC, flags: $(arch_flags))"
fi

# 4b. Explicit "--offload-arch <val>" form passes through with its value.
run_hipcc MACRDNA_STAT_BIN="$WORK/stat-fail" -- --genco --offload-arch gfx90a k.hip -o k.hsaco
if [[ $RC -eq 0 ]] && grep -qx -- '--offload-arch' "$ARGS_OUT" && grep -qx 'gfx90a' "$ARGS_OUT" &&
   [[ "$(grep -c -- '--offload-arch' "$ARGS_OUT")" == 1 ]]; then
  pass "explicit --offload-arch <val> passthrough"
else
  fail "explicit --offload-arch <val> passthrough (rc=$RC, args: $(tr '\n' ' ' < "$ARGS_OUT"))"
fi

# 5. Host-only compiles never need an ISA.
run_hipcc MACRDNA_STAT_BIN="$WORK/stat-fail" -- -c host.cpp -o host.o
if [[ $RC -eq 0 && -z "$(arch_flags)" ]]; then
  pass "host compile does not inject --offload-arch"
else
  fail "host compile does not inject --offload-arch (rc=$RC, flags: $(arch_flags))"
fi

if (( failures )); then
  echo "$failures check(s) failed" >&2
  exit 1
fi
echo "all macrdna-hipcc checks passed"
