#!/usr/bin/env bash
#
# tests/test_recipes_offline.sh — offline contract tests for the isolated app
# recipes (recipes/{llama,sd,loom,gaming}). No network, no GPU, no compilation: the
# recipes run in --dry-run mode against a mock SDK prefix, and run.sh runs
# against a stub `macrdna` that records its arguments.

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
RECIPES="$ROOT/recipes"
APPS=(llama sd loom gaming)

LLAMA_COMMIT="1537a0a8b2f8711d840878b0a0677ab2213c882c"
SD_COMMIT="da1c031c0b1b0d3c4ee1a8fdfaa124be8eb8c723"
LOOM_COMMIT="5fbb30ba847ffadf872e3f2fe527ad4f36f69180"
GAMING_PIN="2.6.1"

TMP="$(mktemp -d "${TMPDIR:-/tmp}/macrdna-recipes.XXXXXX")"
TMP="$(cd "$TMP" && pwd)"
trap 'rm -rf "$TMP"' EXIT

pass=0
fail=0
ok() { pass=$((pass + 1)); printf 'ok   - %s\n' "$1"; }
bad() { fail=$((fail + 1)); printf 'FAIL - %s\n' "$1"; [[ -z "${2:-}" ]] || printf '%s\n' "$2" | sed 's/^/       /'; }

# check <description> <condition...>: pass when the command succeeds.
check() {
  local desc="$1"; shift
  if "$@" >/dev/null 2>&1; then ok "$desc"; else bad "$desc"; fi
}

# Keep every recipe away from the real home directory, SDK prefix and tool checkouts.
export HOME="$TMP/home"
mkdir -p "$HOME"
unset MACRDNA_HOME MACRDNA_APP_SRC_DIR MACRDNA_LIBDRM_MLG_DIR MACRDNA_HRX_PATCH

# --- 1. Syntax, executability, --help -----------------------------------------
for app in "${APPS[@]}"; do
  for script in install.sh run.sh; do
    f="$RECIPES/$app/$script"
    check "$app/$script exists and is executable" test -x "$f"
    check "$app/$script passes bash -n" bash -n "$f"
    out="$("$f" --help 2>&1)"; rc=$?
    if [[ $rc -eq 0 && "$out" == *Usage:* ]]; then ok "$app/$script --help prints usage"; else bad "$app/$script --help prints usage (rc=$rc)" "$out"; fi
    "$f" --definitely-not-an-option >/dev/null 2>&1; rc=$?
    if [[ $rc -eq 2 ]]; then ok "$app/$script rejects unknown options with exit 2"; else bad "$app/$script rejects unknown options with exit 2 (rc=$rc)"; fi
  done
  out="$("$RECIPES/$app/install.sh" --help)"
  for flag in --prefix --dry-run --reconfigure; do
    if [[ "$out" == *"$flag"* ]]; then ok "$app/install.sh --help documents $flag"; else bad "$app/install.sh --help documents $flag"; fi
  done
done
out="$("$RECIPES/llama/install.sh" --help)"
if [[ "$out" == *--vulkan-only* ]]; then ok "llama/install.sh --help documents --vulkan-only"; else bad "llama/install.sh --help documents --vulkan-only"; fi

# --- 2. Static isolation ---------------------------------------------------------
for app in "${APPS[@]}"; do
  if grep -nE '\.\./\.\./build/|third_party/mac_linuxgpu/build-macrdna' "$RECIPES/$app/run.sh" >/dev/null; then
    bad "$app/run.sh never reads ../../build/ or third_party/mac_linuxgpu/build-macrdna" "$(grep -nE '\.\./\.\./build/|third_party/mac_linuxgpu/build-macrdna' "$RECIPES/$app/run.sh")"
  else
    ok "$app/run.sh never reads ../../build/ or third_party/mac_linuxgpu/build-macrdna"
  fi
  if grep -nE '\.\./\.\./build/|third_party/mac_linuxgpu/build-macrdna|/build/macrdna|src/macrdna' "$RECIPES/$app/install.sh" >/dev/null; then
    bad "$app/install.sh never reads the MacRDNA build or source tree" "$(grep -nE '\.\./\.\./build/|third_party/mac_linuxgpu/build-macrdna|/build/macrdna|src/macrdna' "$RECIPES/$app/install.sh")"
  else
    ok "$app/install.sh never reads the MacRDNA build or source tree"
  fi
  if grep -q 'apps/\$APP/bin' "$RECIPES/$app/install.sh" && grep -q 'macrdna.* exec ' "$RECIPES/$app/run.sh"; then
    ok "$app recipe installs under apps/<app>/bin and runs through macrdna exec"
  else
    bad "$app recipe installs under apps/<app>/bin and runs through macrdna exec"
  fi
done

legacy="cin""der"
legacy_hits="$(grep -rniI "$legacy" "$RECIPES" "${BASH_SOURCE[0]}" 2>/dev/null || true)"
if [[ -z "$legacy_hits" ]]; then ok "no legacy product-name references in recipes/ or this test"; else bad "no legacy product-name references in recipes/ or this test" "$legacy_hits"; fi

path_hits="$(grep -rnIE '/Users/|/home/[a-z]' "$RECIPES" || true)"
if [[ -z "$path_hits" ]]; then ok "no local machine paths in recipes/"; else bad "no local machine paths in recipes/" "$path_hits"; fi

# --- 3. Pins and bundled patches ---------------------------------------------------
grep -q "$LLAMA_COMMIT" "$RECIPES/llama/install.sh" && grep -q 'UPSTREAM_TAG="b11379"' "$RECIPES/llama/install.sh" &&
  ok "llama pins b11379 ($LLAMA_COMMIT)" || bad "llama pins b11379 ($LLAMA_COMMIT)"
grep -q "$SD_COMMIT" "$RECIPES/sd/install.sh" && ok "sd pins $SD_COMMIT" || bad "sd pins $SD_COMMIT"
grep -q "$LOOM_COMMIT" "$RECIPES/loom/install.sh" && grep -q 'PNPM_VERSION="10.30.3"' "$RECIPES/loom/install.sh" &&
  ok "loom pins hrx-system $LOOM_COMMIT and pnpm@10.30.3" || bad "loom pins hrx-system $LOOM_COMMIT and pnpm@10.30.3"
grep -q 'DXVK_VERSION="2.6.1"' "$RECIPES/gaming/install.sh" && grep -q 'VKD3D_VERSION="2.14.1"' "$RECIPES/gaming/install.sh" &&
  ok "gaming pins DXVK 2.6.1 and vkd3d-proton 2.14.1" || bad "gaming pins DXVK 2.6.1 and vkd3d-proton 2.14.1"
check "llama bundles patches/sched-staged-inputs.patch" test -s "$RECIPES/llama/patches/sched-staged-inputs.patch"
check "macOS arm64 hrx-system patch is available to the loom recipe" test -s "$ROOT/patches/hrx-system/macrdna-macos-arm64.patch"

# --- 4. --dry-run SDK prerequisite validation -----------------------------------
EMPTY="$TMP/empty-prefix"
MOCK="$TMP/prefix"
mkdir -p "$EMPTY"
mkdir -p "$MOCK/share/vulkan/icd.d" "$MOCK/lib" "$MOCK/include/macrdna-uapi/linux" "$MOCK/bin"
: > "$MOCK/share/vulkan/icd.d/radeon_icd.json"
: > "$MOCK/lib/libmlg_drm.dylib"
: > "$MOCK/include/macrdna-uapi/linux/kfd_ioctl.h"

export MACRDNA_APP_SRC_DIR="$TMP/src-checkout"

expect_commit() { # app
  case "$1" in llama) echo "$LLAMA_COMMIT" ;; sd) echo "$SD_COMMIT" ;; loom) echo "$LOOM_COMMIT" ;; gaming) echo "$GAMING_PIN" ;; esac
}
expect_binaries() { # app
  case "$1" in
    llama) echo "llama-server llama-cli llama-completion llama-bench test-backend-ops test-backend-sched-inputs" ;;
    sd) echo "sd-cli sd-server" ;;
    loom) echo "amdf-info loom-serve" ;;
    gaming) echo "macrdna-wine" ;;
  esac
}
missing_artifact() { case "$1" in loom) echo "libmlg_drm.dylib" ;; *) echo "radeon_icd.json" ;; esac; }

for app in "${APPS[@]}"; do
  inst="$RECIPES/$app/install.sh"

  out="$("$inst" --dry-run --prefix "$EMPTY" 2>&1)"; rc=$?
  if [[ $rc -ne 0 && "$out" == *"$(missing_artifact "$app")"* ]]; then
    ok "$app dry-run fails cleanly without $(missing_artifact "$app")"
  else
    bad "$app dry-run fails cleanly without $(missing_artifact "$app") (rc=$rc)" "$out"
  fi
  if [[ ! -e "$MACRDNA_APP_SRC_DIR" && ! -e "$EMPTY/apps" ]]; then ok "$app failed dry-run changes nothing"; else bad "$app failed dry-run changes nothing"; fi

  out="$("$inst" --dry-run --prefix "$MOCK" 2>&1)"; rc=$?
  if [[ $rc -eq 0 ]]; then ok "$app dry-run succeeds against a mock prefix"; else bad "$app dry-run succeeds against a mock prefix (rc=$rc)" "$out"; fi
  if [[ "$out" == *"$(expect_commit "$app")"* ]]; then ok "$app dry-run prints the pinned commit"; else bad "$app dry-run prints the pinned commit" "$out"; fi
  all_dests=1
  for bin in $(expect_binaries "$app"); do
    [[ "$out" == *"$MOCK/apps/$app/bin/$bin"* ]] || { all_dests=0; bad "$app dry-run prints $MOCK/apps/$app/bin/$bin" "$out"; }
  done
  (( all_dests )) && ok "$app dry-run prints every destination under <prefix>/apps/$app/bin/"
  if [[ ! -e "$MACRDNA_APP_SRC_DIR" && ! -e "$MOCK/apps" ]]; then ok "$app dry-run changes nothing"; else bad "$app dry-run changes nothing"; fi
  if [[ "$out" == *"$MACRDNA_APP_SRC_DIR"* ]]; then ok "$app dry-run honours MACRDNA_APP_SRC_DIR"; else bad "$app dry-run honours MACRDNA_APP_SRC_DIR" "$out"; fi

  out="$(MACRDNA_HOME="$MOCK" "$inst" --dry-run 2>&1)"; rc=$?
  if [[ $rc -eq 0 && "$out" == *"$MOCK/apps/$app/bin"* ]]; then ok "$app dry-run defaults the prefix to MACRDNA_HOME"; else bad "$app dry-run defaults the prefix to MACRDNA_HOME (rc=$rc)" "$out"; fi

  out="$("$inst" --dry-run --reconfigure --prefix "$MOCK" 2>&1)"; rc=$?
  if [[ $rc -eq 0 ]]; then ok "$app dry-run accepts --reconfigure"; else bad "$app dry-run accepts --reconfigure (rc=$rc)" "$out"; fi
done

# loom: the DRM library may come from MACRDNA_LIBDRM_MLG_DIR instead of the prefix.
ALT="$TMP/alt-drm"
mkdir -p "$ALT/lib" "$ALT/include/macrdna-uapi"
: > "$ALT/lib/libmlg_drm.dylib"
mkdir -p "$TMP/icd-only/share/vulkan/icd.d"; : > "$TMP/icd-only/share/vulkan/icd.d/radeon_icd.json"
out="$(MACRDNA_LIBDRM_MLG_DIR="$ALT" "$RECIPES/loom/install.sh" --dry-run --prefix "$EMPTY" 2>&1)"; rc=$?
if [[ $rc -eq 0 && "$out" == *"$ALT/lib/libmlg_drm.dylib"* ]]; then ok "loom dry-run honours MACRDNA_LIBDRM_MLG_DIR"; else bad "loom dry-run honours MACRDNA_LIBDRM_MLG_DIR (rc=$rc)" "$out"; fi

out="$("$RECIPES/llama/install.sh" --dry-run --vulkan-only --prefix "$MOCK" 2>&1)"; rc=$?
if [[ $rc -eq 0 && "$out" == *-DGGML_METAL=OFF* && "$out" == *-DGGML_VULKAN=ON* ]]; then ok "llama --vulkan-only configures -DGGML_METAL=OFF"; else bad "llama --vulkan-only configures -DGGML_METAL=OFF (rc=$rc)" "$out"; fi
out="$("$RECIPES/llama/install.sh" --dry-run --prefix "$MOCK" 2>&1)"
if [[ "$out" == *-DGGML_METAL=ON* && "$out" == *-DGGML_VULKAN=ON* && "$out" == *-DLLAMA_BUILD_SERVER=ON* && "$out" == *-DLLAMA_BUILD_TESTS=ON* ]]; then
  ok "llama default build enables Vulkan, Metal, server and tests"
else
  bad "llama default build enables Vulkan, Metal, server and tests" "$out"
fi
out="$("$RECIPES/sd/install.sh" --dry-run --prefix "$MOCK" 2>&1)"
if [[ "$out" == *-DSD_VULKAN=ON* ]]; then ok "sd builds -DSD_VULKAN=ON"; else bad "sd builds -DSD_VULKAN=ON" "$out"; fi
out="$("$RECIPES/loom/install.sh" --dry-run --prefix "$MOCK" 2>&1)"
if [[ "$out" == *-DLOOM_BUILD=ON* && "$out" == *"-DMACRDNA_LIBDRM_MLG_DIR=$MOCK"* ]]; then ok "loom builds -DLOOM_BUILD=ON against the prefix's libmlg_drm"; else bad "loom builds -DLOOM_BUILD=ON against the prefix's libmlg_drm" "$out"; fi

# A relative --prefix is resolved against the current directory.
out="$(cd "$TMP" && "$RECIPES/sd/install.sh" --dry-run --prefix prefix 2>&1)"; rc=$?
if [[ $rc -eq 0 && "$out" == *"$MOCK/apps/sd/bin/sd-cli"* ]]; then ok "relative --prefix is made absolute"; else bad "relative --prefix is made absolute (rc=$rc)" "$out"; fi

# --- 5. run.sh command construction against a stub macrdna --------------------
STUB="$MOCK/bin/macrdna"
cat > "$STUB" <<'EOF'
#!/usr/bin/env bash
printf '%s\n' "$@" > "${STUB_ARGS_FILE:?}"
EOF
chmod +x "$STUB"
for app_bins in "llama:llama-cli llama-server llama-bench test-backend-ops test-backend-sched-inputs" "sd:sd-cli sd-server" "loom:amdf-info loom-serve" "gaming:macrdna-wine"; do
  app="${app_bins%%:*}"
  mkdir -p "$MOCK/apps/$app/bin"
  for bin in ${app_bins#*:}; do printf '#!/bin/sh\nexit 0\n' > "$MOCK/apps/$app/bin/$bin"; chmod +x "$MOCK/apps/$app/bin/$bin"; done
done
export STUB_ARGS_FILE="$TMP/stub-args"

# run_case <description> <expected args, one per line> <run.sh args...>
run_case() {
  local desc="$1" expected="$2"; shift 2
  rm -f "$STUB_ARGS_FILE"
  local out rc actual
  out="$("$@" 2>&1)"; rc=$?
  actual="$(cat "$STUB_ARGS_FILE" 2>/dev/null || true)"
  if [[ $rc -eq 0 && "$actual" == "$expected" ]]; then ok "$desc"; else bad "$desc (rc=$rc)" "expected:
$expected
actual:
$actual
$out"; fi
}

L="$MOCK/apps/llama/bin"
run_case "llama bench: Vulkan0 preset through macrdna exec vulkan" \
"exec
vulkan
--
$L/llama-bench
-m
m.gguf
-dev
Vulkan0
-ngl
99" \
  "$RECIPES/llama/run.sh" --prefix "$MOCK" bench -m m.gguf

run_case "llama serve: heterogeneous Vulkan0,MTL0 preset adds layer split and tensor split" \
"exec
vulkan
--
$L/llama-server
-m
m.gguf
-dev
Vulkan0,MTL0
-ngl
99
-sm
layer
-ts
3,1
--port
8080" \
  "$RECIPES/llama/run.sh" --prefix "$MOCK" serve --hetero --ts 3,1 -m m.gguf -- --port 8080

run_case "llama run: pass-through arguments reach llama-cli" \
"exec
vulkan
--
$L/llama-cli
-m
m.gguf
-dev
Vulkan0
-ngl
99
-p
hello" \
  "$RECIPES/llama/run.sh" --prefix "$MOCK" run -m m.gguf -p hello

run_case "llama bench: heterogeneous --hetero --ts uses '/' separator for llama-bench" \
"exec
vulkan
--
$L/llama-bench
-m
m.gguf
-dev
Vulkan0/MTL0
-ngl
99
-sm
layer
-ts
50/50" \
  "$RECIPES/llama/run.sh" --prefix "$MOCK" bench -m m.gguf --hetero --ts 50,50

run_case "llama test-ops with arguments runs only test-backend-ops" \
"exec
vulkan
--
$L/test-backend-ops
test
-o
ADD" \
  "$RECIPES/llama/run.sh" --prefix "$MOCK" test-ops -o ADD

out="$("$RECIPES/llama/run.sh" --prefix "$MOCK" --dry-run test-ops 2>&1)"
if [[ "$(grep -c . <<<"$out")" -eq 3 && "$out" == *"test-backend-sched-inputs"* && "$out" == *"MUL_MAT"* ]]; then ok "llama test-ops --dry-run prints ADD, MUL_MAT and sched-inputs"; else bad "llama test-ops --dry-run prints ADD, MUL_MAT and sched-inputs" "$out"; fi

"$RECIPES/llama/run.sh" --prefix "$MOCK" bench >/dev/null 2>&1; rc=$?
if [[ $rc -eq 2 ]]; then ok "llama bench without --model fails with exit 2"; else bad "llama bench without --model fails with exit 2 (rc=$rc)"; fi
out="$("$RECIPES/llama/run.sh" --prefix "$EMPTY" bench -m m.gguf 2>&1)"; rc=$?
if [[ $rc -eq 1 && "$out" == *"not found"* ]]; then ok "llama run.sh fails cleanly without an installed SDK"; else bad "llama run.sh fails cleanly without an installed SDK (rc=$rc)" "$out"; fi
mkdir -p "$TMP/no-app/bin"; cp "$STUB" "$TMP/no-app/bin/macrdna"
out="$("$RECIPES/llama/run.sh" --prefix "$TMP/no-app" bench -m m.gguf 2>&1)"; rc=$?
if [[ $rc -eq 1 && "$out" == *"app install llama"* ]]; then ok "llama run.sh points at 'macrdna app install' when the app is missing"; else bad "llama run.sh points at 'macrdna app install' when the app is missing (rc=$rc)" "$out"; fi

run_case "sd run: sd-cli through macrdna exec vulkan" \
"exec
vulkan
--
$MOCK/apps/sd/bin/sd-cli
-p
a cat" \
  "$RECIPES/sd/run.sh" --prefix "$MOCK" run -- -p "a cat"

run_case "sd serve: sd-server through macrdna exec vulkan" \
"exec
vulkan
--
$MOCK/apps/sd/bin/sd-server" \
  "$RECIPES/sd/run.sh" --prefix "$MOCK" serve

run_case "loom info: amdf-info --activate --details" \
"exec
drm
--
$MOCK/apps/loom/bin/amdf-info
--activate
--details" \
  "$RECIPES/loom/run.sh" --prefix "$MOCK" info

run_case "loom serve: loom-serve with model and default device flags" \
"exec
drm
--
$MOCK/apps/loom/bin/loom-serve
--model=pkg
--device=amdgpu://?completion_spin_ns=4294967295
--pool_backing=fixed
--port=8080" \
  "$RECIPES/loom/run.sh" --prefix "$MOCK" serve --model pkg -- --port=8080

run_case "loom serve honours an explicit --device" \
"exec
drm
--
$MOCK/apps/loom/bin/loom-serve
--model=pkg
--pool_backing=fixed
--device=amdgpu://" \
  "$RECIPES/loom/run.sh" --prefix "$MOCK" serve --model pkg -- --device=amdgpu://

run_case "loom run <tool> passes the remaining arguments" \
"exec
drm
--
$MOCK/apps/loom/bin/amdf-info
--activate" \
  "$RECIPES/loom/run.sh" --prefix "$MOCK" run amdf-info --activate

"$RECIPES/loom/run.sh" --prefix "$MOCK" run ../evil >/dev/null 2>&1; rc=$?
if [[ $rc -eq 2 ]]; then ok "loom run rejects tools outside the installed set"; else bad "loom run rejects tools outside the installed set (rc=$rc)"; fi

run_case "gaming run: game.exe through macrdna exec vulkan" \
"exec
vulkan
--
$MOCK/apps/gaming/bin/macrdna-wine
game.exe" \
  "$RECIPES/gaming/run.sh" --prefix "$MOCK" game.exe

run_case "gaming run with --output/--mode forwards scanout flags" \
"exec
vulkan
--output
DP-1
--mode
fullscreen
--
$MOCK/apps/gaming/bin/macrdna-wine
game.exe" \
  "$RECIPES/gaming/run.sh" --prefix "$MOCK" --output DP-1 --mode fullscreen game.exe

# run.sh installed at <prefix>/libexec/macrdna/recipes/<app>/ finds its own prefix.
mkdir -p "$MOCK/libexec/macrdna/recipes"
cp -R "$RECIPES/llama" "$MOCK/libexec/macrdna/recipes/llama"
out="$("$MOCK/libexec/macrdna/recipes/llama/run.sh" --dry-run bench -m m.gguf 2>&1)"
if [[ "$out" == *"$MOCK/bin/macrdna"* && "$out" == *"$L/llama-bench"* ]]; then ok "installed run.sh resolves its prefix from its own location"; else bad "installed run.sh resolves its prefix from its own location" "$out"; fi

# --- Summary ----------------------------------------------------------------------
printf '\n%d passed, %d failed\n' "$pass" "$fail"
[[ $fail -eq 0 ]]
