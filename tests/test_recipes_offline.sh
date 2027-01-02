#!/usr/bin/env bash
#
# tests/test_recipes_offline.sh — offline contract tests for the isolated app
# recipes (recipes/{llama,sd,loom,gaming}), for the gaming recipe's CrossOver bottle setup
# and for the universal RADV staging the gaming recipe relies on. No network, no GPU, and
# macrdna itself is not built: the recipes run in --dry-run mode against a mock SDK prefix,
# run.sh runs against a stub `macrdna` that records its arguments, the gaming installer runs
# against local fixture archives and stub Wine and CrossOver tools, bottle.sh runs against
# throwaway CrossOver bottles, and install-prefix.sh stages throwaway universal dylibs built
# with the system toolchain.

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
RECIPES="$ROOT/recipes"
APPS=(llama sd loom gaming)

LLAMA_COMMIT="1537a0a8b2f8711d840878b0a0677ab2213c882c"
SD_COMMIT="da1c031c0b1b0d3c4ee1a8fdfaa124be8eb8c723"
LOOM_COMMIT="5fbb30ba847ffadf872e3f2fe527ad4f36f69180"
GAMING_PIN="2.6.1"
GAMING_DXVK_SHA256="7ee0bef415910c943d3bda47d9d6821b9c8ca7a74f1e9f6151707d268cf3ce7f"
GAMING_VKD3D_SHA256="ac70ccfe01d610b51ca67a0a44e4f24f5da29c665facc0c2faf47e0818d23168"
GAMING_VULKAN_VERSION="1.4.363.0"
GAMING_VULKAN_HEADERS_SHA256="4a078be12bef21cfebc09d878b77a63cff9d68f899254a0b00d0e37ef73e7f7e"
GAMING_VULKAN_LOADER_SHA256="941eff558fc74f248745fb7df367640cf89a8457f216dae498a74ae14b6ba6f7"

TMP="$(mktemp -d "${TMPDIR:-/tmp}/macrdna-recipes.XXXXXX")"
TMP="$(cd "$TMP" && pwd)"
trap 'rm -rf "$TMP"' EXIT

pass=0
fail=0
ok() { pass=$((pass + 1)); printf 'ok   - %s\n' "$1"; }
bad() { fail=$((fail + 1)); printf 'FAIL - %s\n' "$1"; [[ -z "${2:-}" ]] || printf '%s\n' "$2" | sed 's/^/       /'; }
skip() { printf 'skip - %s\n' "$1"; }

# check <description> <condition...>: pass when the command succeeds.
check() {
  local desc="$1"; shift
  if "$@" >/dev/null 2>&1; then ok "$desc"; else bad "$desc"; fi
}

# Keep every recipe away from the real home directory, SDK prefix and tool checkouts.
export HOME="$TMP/home"
mkdir -p "$HOME"
unset MACRDNA_HOME MACRDNA_APP_SRC_DIR MACRDNA_LIBDRM_MLG_DIR MACRDNA_HRX_PATCH
unset WINEPREFIX WINEDLLOVERRIDES MACRDNA_WINE_BIN MLG_WSI_OUTPUT MLG_WSI_MODE STUB_EXEC_OUTPUT CX_BOTTLE CX_BOTTLE_PATH
unset MACRDNA_DXVK_URL MACRDNA_DXVK_SHA256 MACRDNA_VKD3D_URL MACRDNA_VKD3D_SHA256
unset MACRDNA_VULKAN_HEADERS_URL MACRDNA_VULKAN_HEADERS_SHA256 MACRDNA_VULKAN_LOADER_URL MACRDNA_VULKAN_LOADER_SHA256
unset CX_LIBVULKAN CX_GRAPHICS_BACKEND CX_ENV VULKAN_SDK DYLD_FALLBACK_LIBRARY_PATH MACOS_MIN_VERSION MACOSX_DEPLOYMENT_TARGET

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
BOTTLE_SH="$RECIPES/gaming/bottle.sh"
check "gaming/bottle.sh exists and is executable" test -x "$BOTTLE_SH"
check "gaming/bottle.sh passes bash -n" bash -n "$BOTTLE_SH"
check "gaming/bottle.sh passes bash -n under /bin/bash" /bin/bash -n "$BOTTLE_SH"
out="$("$BOTTLE_SH" --help 2>&1)"; rc=$?
if [[ $rc -eq 0 && "$out" == *Usage:* ]]; then ok "gaming/bottle.sh --help prints usage"; else bad "gaming/bottle.sh --help prints usage (rc=$rc)" "$out"; fi
"$BOTTLE_SH" --definitely-not-an-option >/dev/null 2>&1; rc=$?
if [[ $rc -eq 2 ]]; then ok "gaming/bottle.sh rejects unknown options with exit 2"; else bad "gaming/bottle.sh rejects unknown options with exit 2 (rc=$rc)"; fi
out="$("$RECIPES/gaming/install.sh" --help)"
for flag in --no-vulkan-loader cmake MACRDNA_VULKAN_HEADERS_URL MACRDNA_VULKAN_HEADERS_SHA256 MACRDNA_VULKAN_LOADER_URL MACRDNA_VULKAN_LOADER_SHA256; do
  if [[ "$out" == *"$flag"* ]]; then ok "gaming/install.sh --help documents $flag"; else bad "gaming/install.sh --help documents $flag"; fi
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
  # shellcheck disable=SC2016
  if grep -q 'apps/\$APP/bin' "$RECIPES/$app/install.sh" && grep -q 'macrdna.* exec ' "$RECIPES/$app/run.sh"; then
    ok "$app recipe installs under apps/<app>/bin and runs through macrdna exec"
  else
    bad "$app recipe installs under apps/<app>/bin and runs through macrdna exec"
  fi
done

if grep -nE '\.\./\.\./build/|third_party/mac_linuxgpu/build-macrdna|/build/macrdna|src/macrdna' "$RECIPES/gaming/bottle.sh" >/dev/null; then
  bad "gaming/bottle.sh never reads the MacRDNA build or source tree" "$(grep -nE '\.\./\.\./build/|third_party/mac_linuxgpu/build-macrdna|/build/macrdna|src/macrdna' "$RECIPES/gaming/bottle.sh")"
else
  ok "gaming/bottle.sh never reads the MacRDNA build or source tree"
fi

legacy="cin""der"
legacy_hits="$(grep -rniI "$legacy" "$RECIPES" "${BASH_SOURCE[0]}" 2>/dev/null || true)"
if [[ -z "$legacy_hits" ]]; then ok "no legacy product-name references in recipes/ or this test"; else bad "no legacy product-name references in recipes/ or this test" "$legacy_hits"; fi

path_hits="$(grep -rnIE '/Users/|/home/[a-z]' "$RECIPES" || true)"
if [[ -z "$path_hits" ]]; then ok "no local machine paths in recipes/"; else bad "no local machine paths in recipes/" "$path_hits"; fi

# --- 3. Pins and bundled patches ---------------------------------------------------
if grep -q "$LLAMA_COMMIT" "$RECIPES/llama/install.sh" && grep -q 'UPSTREAM_TAG="b11379"' "$RECIPES/llama/install.sh"; then
  ok "llama pins b11379 ($LLAMA_COMMIT)"
else
  bad "llama pins b11379 ($LLAMA_COMMIT)"
fi
if grep -q "$SD_COMMIT" "$RECIPES/sd/install.sh"; then
  ok "sd pins $SD_COMMIT"
else
  bad "sd pins $SD_COMMIT"
fi
if grep -q "$LOOM_COMMIT" "$RECIPES/loom/install.sh" && grep -q 'PNPM_VERSION="10.30.3"' "$RECIPES/loom/install.sh"; then
  ok "loom pins hrx-system $LOOM_COMMIT and pnpm@10.30.3"
else
  bad "loom pins hrx-system $LOOM_COMMIT and pnpm@10.30.3"
fi
if grep -q 'DXVK_VERSION="2.6.1"' "$RECIPES/gaming/install.sh" && grep -q 'VKD3D_VERSION="2.14.1"' "$RECIPES/gaming/install.sh"; then
  ok "gaming pins DXVK 2.6.1 and vkd3d-proton 2.14.1"
else
  bad "gaming pins DXVK 2.6.1 and vkd3d-proton 2.14.1"
fi
if grep -q "$GAMING_DXVK_SHA256" "$RECIPES/gaming/install.sh" && grep -q "$GAMING_VKD3D_SHA256" "$RECIPES/gaming/install.sh"; then
  ok "gaming pins the SHA-256 of both release archives"
else
  bad "gaming pins the SHA-256 of both release archives"
fi
if grep -q "VULKAN_LOADER_VERSION=\"$GAMING_VULKAN_VERSION\"" "$RECIPES/gaming/install.sh"; then
  ok "gaming pins Vulkan-Headers and Vulkan-Loader $GAMING_VULKAN_VERSION"
else
  bad "gaming pins Vulkan-Headers and Vulkan-Loader $GAMING_VULKAN_VERSION"
fi
if grep -q "$GAMING_VULKAN_HEADERS_SHA256" "$RECIPES/gaming/install.sh" && grep -q "$GAMING_VULKAN_LOADER_SHA256" "$RECIPES/gaming/install.sh"; then
  ok "gaming pins the SHA-256 of the Vulkan-Headers and Vulkan-Loader archives"
else
  bad "gaming pins the SHA-256 of the Vulkan-Headers and Vulkan-Loader archives"
fi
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
# run.sh probes `exec --help` for --output: answer like a build with (or without) it.
if [[ "${1:-}" == exec && "${2:-}" == --help ]]; then
  echo "Usage: macrdna exec <vulkan|hip|hsa|drm> -- <command> [args...]"
  [[ -z "${STUB_EXEC_OUTPUT:-}" ]] || echo "  --output <DP-1|auto>   Present directly on a display connector"
  exit 0
fi
printf '%s\n' "$@" > "${STUB_ARGS_FILE:?}"
printf '%s\n' "WINEPREFIX=${WINEPREFIX-}" "MACRDNA_WINE_BIN=${MACRDNA_WINE_BIN-}" \
  "MLG_WSI_OUTPUT=${MLG_WSI_OUTPUT-}" "MLG_WSI_MODE=${MLG_WSI_MODE-}" > "${STUB_ENV_FILE:-/dev/null}"
EOF
chmod +x "$STUB"
for app_bins in "llama:llama-cli llama-server llama-bench test-backend-ops test-backend-sched-inputs" "sd:sd-cli sd-server" "loom:amdf-info loom-serve" "gaming:macrdna-wine"; do
  app="${app_bins%%:*}"
  mkdir -p "$MOCK/apps/$app/bin"
  for bin in ${app_bins#*:}; do printf '#!/bin/sh\nexit 0\n' > "$MOCK/apps/$app/bin/$bin"; chmod +x "$MOCK/apps/$app/bin/$bin"; done
done
export STUB_ARGS_FILE="$TMP/stub-args"
export STUB_ENV_FILE="$TMP/stub-env"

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

# run_env_case <description> <expected args> <expected environment> <command...>: like
# run_case, and also compares the environment the stub saw (see stub_env).
run_env_case() {
  local desc="$1" expected="$2" expected_env="$3"; shift 3
  rm -f "$STUB_ARGS_FILE" "$STUB_ENV_FILE"
  local out rc actual actual_env
  out="$("$@" 2>&1)"; rc=$?
  actual="$(cat "$STUB_ARGS_FILE" 2>/dev/null || true)"
  actual_env="$(cat "$STUB_ENV_FILE" 2>/dev/null || true)"
  if [[ $rc -eq 0 && "$actual" == "$expected" && "$actual_env" == "$expected_env" ]]; then ok "$desc"; else bad "$desc (rc=$rc)" "expected:
$expected
$expected_env
actual:
$actual
$actual_env
$out"; fi
}

# stub_env [WINEPREFIX [MACRDNA_WINE_BIN [MLG_WSI_OUTPUT [MLG_WSI_MODE]]]]: the environment
# lines the stub records.
stub_env() { printf 'WINEPREFIX=%s\nMACRDNA_WINE_BIN=%s\nMLG_WSI_OUTPUT=%s\nMLG_WSI_MODE=%s' "${1-}" "${2-}" "${3-}" "${4-}"; }

# expect_exit <description> <exit code> <command...>: pass when the command exits with that code.
expect_exit() {
  local desc="$1" want="$2"; shift 2
  local out rc
  out="$("$@" 2>&1)"; rc=$?
  if [[ $rc -eq $want ]]; then ok "$desc"; else bad "$desc (rc=$rc, expected $want)" "$out"; fi
}

# in_dir <dir> <command...>: run the command from <dir>.
in_dir() { local dir="$1"; shift; (cd "$dir" && "$@"); }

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

G="$MOCK/apps/gaming/bin/macrdna-wine"
GAMING_RUN="$RECIPES/gaming/run.sh"

run_case "gaming run: game.exe through macrdna exec vulkan" \
"exec
vulkan
--
$G
game.exe" \
  "$GAMING_RUN" --prefix "$MOCK" game.exe

# `macrdna app run gaming -- <args>` hands run.sh the mode word `run` ahead of <args>.
run_case "gaming run: the run mode word is not passed on to Wine" \
"exec
vulkan
--
$G
game.exe
-windowed" \
  "$GAMING_RUN" --prefix "$MOCK" run -- game.exe -windowed

run_case "gaming run: only the first run is the mode word" \
"exec
vulkan
--
$G
run" \
  "$GAMING_RUN" --prefix "$MOCK" run run

# /bin/bash is 3.2 on macOS: empty arrays must not trip `set -u`.
run_case "gaming run: works under /bin/bash" \
"exec
vulkan
--
$G
game.exe" \
  /bin/bash "$GAMING_RUN" --prefix "$MOCK" run game.exe

export STUB_EXEC_OUTPUT=1
run_env_case "gaming run: --output/--mode go to macrdna exec when it advertises --output" \
"exec
vulkan
--output
DP-1
--mode
fullscreen
--
$G
game.exe" \
"$(stub_env)" \
  "$GAMING_RUN" --prefix "$MOCK" --output DP-1 --mode fullscreen game.exe
unset STUB_EXEC_OUTPUT

run_env_case "gaming run: --output/--mode become MLG_WSI_* when macrdna exec lacks --output" \
"exec
vulkan
--
$G
game.exe" \
"$(stub_env "" "" auto windowed)" \
  "$GAMING_RUN" --prefix "$MOCK" --output auto --mode windowed game.exe

run_env_case "gaming run: --bottle and --wine are exported, a relative bottle made absolute" \
"exec
vulkan
--
$G
game.exe" \
"$(stub_env "$TMP/games/prefix" /opt/wine/bin/wine)" \
  in_dir "$TMP" "$GAMING_RUN" --prefix "$MOCK" run --bottle games/prefix --wine /opt/wine/bin/wine -- game.exe

run_env_case "gaming run: --bottle keeps an absolute path with spaces intact" \
"exec
vulkan
--
$G
game.exe" \
"$(stub_env "$TMP/Application Support/bottle")" \
  "$GAMING_RUN" --prefix "$MOCK" --bottle "$TMP/Application Support/bottle" game.exe

expect_exit "gaming run rejects the serve mode with exit 2" 2 "$GAMING_RUN" --prefix "$MOCK" serve game.exe
expect_exit "gaming run rejects the bench mode with exit 2" 2 "$GAMING_RUN" --prefix "$MOCK" bench
expect_exit "gaming run rejects an unknown --mode with exit 2" 2 "$GAMING_RUN" --prefix "$MOCK" --mode borderless game.exe
expect_exit "gaming run needs a value after --output" 2 "$GAMING_RUN" --prefix "$MOCK" --output
expect_exit "gaming run without a game exits with 2" 2 "$GAMING_RUN" --prefix "$MOCK" run
out="$("$GAMING_RUN" run --help 2>&1)"; rc=$?
if [[ $rc -eq 0 && "$out" == *Usage:* ]]; then ok "gaming run.sh run --help prints usage"; else bad "gaming run.sh run --help prints usage (rc=$rc)" "$out"; fi

# --dry-run needs neither the macrdna CLI nor the installed recipe.
out="$("$GAMING_RUN" --prefix "$EMPTY" --dry-run run --bottle "$TMP/b" --output DP-1 game.exe 2>&1)"; rc=$?
if [[ $rc -eq 0 && "$out" == "WINEPREFIX=$TMP/b $EMPTY/bin/macrdna exec vulkan --output DP-1 -- $EMPTY/apps/gaming/bin/macrdna-wine game.exe"* ]]; then
  ok "gaming run --dry-run prints the command without an installed SDK"
else
  bad "gaming run --dry-run prints the command without an installed SDK (rc=$rc)" "$out"
fi
out="$("$GAMING_RUN" --prefix "$MOCK" --dry-run --output DP-1 game.exe 2>&1)"; rc=$?
if [[ $rc -eq 0 && "$out" == "MLG_WSI_OUTPUT=DP-1 $MOCK/bin/macrdna exec vulkan -- $G game.exe"* ]]; then
  ok "gaming run --dry-run shows the MLG_WSI_* form when macrdna exec lacks --output"
else
  bad "gaming run --dry-run shows the MLG_WSI_* form when macrdna exec lacks --output (rc=$rc)" "$out"
fi
out="$("$GAMING_RUN" --prefix "$EMPTY" game.exe 2>&1)"; rc=$?
if [[ $rc -eq 1 && "$out" == *"not found"* ]]; then ok "gaming run.sh fails cleanly without an installed SDK"; else bad "gaming run.sh fails cleanly without an installed SDK (rc=$rc)" "$out"; fi
mkdir -p "$TMP/no-gaming/bin"; cp "$STUB" "$TMP/no-gaming/bin/macrdna"
out="$("$GAMING_RUN" --prefix "$TMP/no-gaming" game.exe 2>&1)"; rc=$?
if [[ $rc -eq 1 && "$out" == *"app install gaming"* ]]; then ok "gaming run.sh points at 'macrdna app install' when the recipe is missing"; else bad "gaming run.sh points at 'macrdna app install' when the recipe is missing (rc=$rc)" "$out"; fi

# run.sh installed at <prefix>/libexec/macrdna/recipes/<app>/ finds its own prefix.
mkdir -p "$MOCK/libexec/macrdna/recipes"
cp -R "$RECIPES/llama" "$MOCK/libexec/macrdna/recipes/llama"
out="$("$MOCK/libexec/macrdna/recipes/llama/run.sh" --dry-run bench -m m.gguf 2>&1)"
if [[ "$out" == *"$MOCK/bin/macrdna"* && "$out" == *"$L/llama-bench"* ]]; then ok "installed run.sh resolves its prefix from its own location"; else bad "installed run.sh resolves its prefix from its own location" "$out"; fi

# --- 6. gaming installer, launcher and run.sh against fixture archives -------------------
# Archives with the layout of the pinned releases, served through file:// URLs and checked
# against their own SHA-256, and a stub Wine: no network and no Wine needed.
have_vk_tools=1
for vk_tool in cmake lipo install_name_tool codesign cc; do command -v "$vk_tool" >/dev/null 2>&1 || have_vk_tools=0; done
if command -v zstd >/dev/null 2>&1 && command -v shasum >/dev/null 2>&1 && (( have_vk_tools )); then
  FX="$TMP/gaming-fixture"
  mkdir -p "$FX/src/dxvk-2.6.1/x64" "$FX/src/dxvk-2.6.1/x32" "$FX/src/vkd3d-proton-2.14.1/x64" "$FX/src/vkd3d-proton-2.14.1/x86"
  for dll in d3d8 d3d9 d3d10core d3d11 dxgi; do
    printf 'dxvk-x64-%s\n' "$dll" > "$FX/src/dxvk-2.6.1/x64/$dll.dll"
    printf 'dxvk-x32-%s\n' "$dll" > "$FX/src/dxvk-2.6.1/x32/$dll.dll"
  done
  for dll in d3d12 d3d12core; do
    printf 'vkd3d-x64-%s\n' "$dll" > "$FX/src/vkd3d-proton-2.14.1/x64/$dll.dll"
    printf 'vkd3d-x86-%s\n' "$dll" > "$FX/src/vkd3d-proton-2.14.1/x86/$dll.dll"
  done
  COPYFILE_DISABLE=1 tar -czf "$FX/dxvk.tar.gz" -C "$FX/src" dxvk-2.6.1
  COPYFILE_DISABLE=1 tar -cf - -C "$FX/src" vkd3d-proton-2.14.1 | zstd -q -o "$FX/vkd3d.tar.zst"
  # Vulkan-Headers and Vulkan-Loader stand-ins: the headers archive installs one header, the
  # loader archive builds loader/libvulkan.1.dylib exporting the two proc-address entry
  # points, both with the single top-level directory of a GitHub tag archive.
  mkdir -p "$FX/src/Vulkan-Headers-stub/include/vulkan" "$FX/src/Vulkan-Loader-stub/loader"
  printf '#define VK_HEADER_VERSION 1\n' > "$FX/src/Vulkan-Headers-stub/include/vulkan/vulkan.h"
  cat > "$FX/src/Vulkan-Headers-stub/CMakeLists.txt" <<'EOF'
cmake_minimum_required(VERSION 3.10)
project(VulkanHeadersStub NONE)
option(VULKAN_HEADERS_ENABLE_TESTS "unused" OFF)
option(VULKAN_HEADERS_ENABLE_MODULE "unused" OFF)
install(FILES include/vulkan/vulkan.h DESTINATION include/vulkan)
EOF
  cat > "$FX/src/Vulkan-Loader-stub/loader/stub.c" <<'EOF'
#include <stddef.h>
void *vkGetInstanceProcAddr(void *instance, const char *name) { (void)instance; (void)name; return NULL; }
void *vkGetDeviceProcAddr(void *device, const char *name) { (void)device; (void)name; return NULL; }
EOF
  cat > "$FX/src/Vulkan-Loader-stub/CMakeLists.txt" <<'EOF'
cmake_minimum_required(VERSION 3.10)
project(VulkanLoaderStub C)
option(BUILD_TESTS "unused" OFF)
option(LOADER_USE_UNSAFE_FILE_SEARCH "unused" OFF)
add_library(vulkan SHARED loader/stub.c)
set_target_properties(vulkan PROPERTIES VERSION 1 SOVERSION 1
  LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/loader")
EOF
  COPYFILE_DISABLE=1 tar -czf "$FX/vulkan-headers.tar.gz" -C "$FX/src" Vulkan-Headers-stub
  COPYFILE_DISABLE=1 tar -czf "$FX/vulkan-loader.tar.gz" -C "$FX/src" Vulkan-Loader-stub
  fx_vk_headers_url="file://$FX/vulkan-headers.tar.gz"
  fx_vk_loader_url="file://$FX/vulkan-loader.tar.gz"
  fx_vk_headers_sha="$(shasum -a 256 "$FX/vulkan-headers.tar.gz" | awk '{print $1}')"
  fx_vk_loader_sha="$(shasum -a 256 "$FX/vulkan-loader.tar.gz" | awk '{print $1}')"
  mkdir -p "$FX/tmp"
  fx_dxvk_url="file://$FX/dxvk.tar.gz"
  fx_vkd3d_url="file://$FX/vkd3d.tar.zst"
  fx_dxvk_sha="$(shasum -a 256 "$FX/dxvk.tar.gz" | awk '{print $1}')"
  fx_vkd3d_sha="$(shasum -a 256 "$FX/vkd3d.tar.zst" | awk '{print $1}')"
  fx_cache="$FX/cache"
  # gaming_install <prefix> [install.sh args...]: run the installer, under the stock
  # /bin/bash, against the fixtures; scratch builds go to $FX/tmp.
  gaming_install() {
    local prefix="$1"; shift
    TMPDIR="$FX/tmp" MACRDNA_DXVK_URL="$fx_dxvk_url" MACRDNA_VKD3D_URL="$fx_vkd3d_url" \
      MACRDNA_DXVK_SHA256="$fx_dxvk_sha" MACRDNA_VKD3D_SHA256="$fx_vkd3d_sha" \
      MACRDNA_VULKAN_HEADERS_URL="$fx_vk_headers_url" MACRDNA_VULKAN_HEADERS_SHA256="$fx_vk_headers_sha" \
      MACRDNA_VULKAN_LOADER_URL="$fx_vk_loader_url" MACRDNA_VULKAN_LOADER_SHA256="$fx_vk_loader_sha" \
      MACRDNA_APP_SRC_DIR="$fx_cache" /bin/bash "${GAMING_INSTALL_SCRIPT:-$RECIPES/gaming/install.sh}" --prefix "$prefix" "$@"
  }
  new_sdk() { mkdir -p "$1/share/vulkan/icd.d" "$1/bin"; : > "$1/share/vulkan/icd.d/radeon_icd.json"; }

  FP="$TMP/gaming-sdk"
  new_sdk "$FP"
  out="$(gaming_install "$FP" 2>&1)"; rc=$?
  if [[ $rc -eq 0 && -x "$FP/apps/gaming/bin/macrdna-wine" && "$out" == *"dxvk-2.6.1.tar.gz (SHA-256 verified)"* ]]; then
    ok "gaming install.sh installs the launcher from SHA-256 verified archives"
  else
    bad "gaming install.sh installs the launcher from SHA-256 verified archives (rc=$rc)" "$out"
  fi
  if [[ -x "$FP/apps/gaming/bin/bench_micro" && -f "$FP/apps/gaming/bench/bench.py" && -f "$FP/apps/gaming/bench/bench_pad.c" ]]; then
    ok "gaming install.sh builds bench_micro and stages the gaming bench harness"
  else
    bad "gaming install.sh builds bench_micro and stages the gaming bench harness"
  fi
  out="$("$FP/apps/gaming/bin/bench_micro" --help 2>&1)"; rc=$?
  if [[ $rc -eq 0 && "$out" == *"cs_rate"* && "$out" == *"ib_copy"* && "$out" == *"desc_load"* ]]; then
    ok "bench_micro --help prints all subtests"
  else
    bad "bench_micro --help prints all subtests (rc=$rc)" "$out"
  fi
  expect_exit "bench_micro rejects unknown --test with exit 2" 2 "$FP/apps/gaming/bin/bench_micro" --test bogus
  dll_ok=1
  for entry in dxvk/x64/d3d11:dxvk-x64-d3d11 dxvk/x32/dxgi:dxvk-x32-dxgi vkd3d-proton/x64/d3d12:vkd3d-x64-d3d12 vkd3d-proton/x86/d3d12core:vkd3d-x86-d3d12core; do
    [[ "$(cat "$FP/apps/gaming/dlls/${entry%%:*}.dll" 2>/dev/null)" == "${entry#*:}" ]] || dll_ok=0
  done
  if (( dll_ok )); then ok "gaming install.sh extracts the 64-bit and 32-bit DLLs"; else bad "gaming install.sh extracts the 64-bit and 32-bit DLLs"; fi
  if [[ -z "$(find "$fx_cache" "$FP/apps" -name '*.tmp' 2>/dev/null)" ]]; then ok "gaming install.sh leaves no .tmp files behind"; else bad "gaming install.sh leaves no .tmp files behind"; fi

  # The universal Khronos loader: both slices, a relocatable install name, the dev symlink,
  # the deployment target, and no scratch directory left behind.
  fx_lib="$FP/apps/gaming/lib/libvulkan.1.dylib"
  fx_lib_archs="$(lipo -archs "$fx_lib" 2>/dev/null)"
  if [[ " $fx_lib_archs " == *" arm64 "* && " $fx_lib_archs " == *" x86_64 "* ]]; then
    ok "gaming install.sh builds libvulkan.1.dylib as a universal arm64 + x86_64 library"
  else
    bad "gaming install.sh builds libvulkan.1.dylib as a universal arm64 + x86_64 library (archs: $fx_lib_archs)" "$out"
  fi
  vk_ids_ok=1
  for vk_arch in arm64 x86_64; do
    [[ "$(otool -arch "$vk_arch" -D "$fx_lib" 2>/dev/null | tail -n 1)" == "@rpath/libvulkan.1.dylib" ]] || vk_ids_ok=0
  done
  if (( vk_ids_ok )); then ok "gaming install.sh gives libvulkan.1.dylib the install name @rpath/libvulkan.1.dylib in both slices"; else bad "gaming install.sh gives libvulkan.1.dylib the install name @rpath/libvulkan.1.dylib in both slices"; fi
  if [[ -L "$FP/apps/gaming/lib/libvulkan.dylib" && "$(readlink "$FP/apps/gaming/lib/libvulkan.dylib")" == libvulkan.1.dylib ]]; then ok "gaming install.sh links libvulkan.dylib to libvulkan.1.dylib"; else bad "gaming install.sh links libvulkan.dylib to libvulkan.1.dylib"; fi
  if codesign --verify "$fx_lib" >/dev/null 2>&1 && nm -gU "$fx_lib" 2>/dev/null | grep -q 'vkGetInstanceProcAddr'; then ok "gaming install.sh signs libvulkan.1.dylib and keeps its exports"; else bad "gaming install.sh signs libvulkan.1.dylib and keeps its exports"; fi
  if otool -l -arch arm64 "$fx_lib" 2>/dev/null | grep -q 'minos 15.0'; then ok "gaming install.sh builds the Vulkan loader for macOS 15.0 by default"; else bad "gaming install.sh builds the Vulkan loader for macOS 15.0 by default"; fi
  if [[ -z "$(ls -A "$FX/tmp")" ]]; then ok "gaming install.sh removes its Vulkan loader build directory"; else bad "gaming install.sh removes its Vulkan loader build directory" "$(ls -A "$FX/tmp")"; fi

  fx_dxvk_url="file://$FX/missing.tar.gz"
  out="$(gaming_install "$FP" 2>&1)"; rc=$?
  if [[ $rc -eq 0 && "$out" == *"using cached dxvk-2.6.1.tar.gz"* ]]; then ok "gaming install.sh reuses a cached archive that still matches its SHA-256"; else bad "gaming install.sh reuses a cached archive that still matches its SHA-256 (rc=$rc)" "$out"; fi
  fx_dxvk_url="file://$FX/dxvk.tar.gz"

  printf 'junk' >> "$fx_cache/dxvk-2.6.1.tar.gz"
  out="$(gaming_install "$FP" 2>&1)"; rc=$?
  if [[ $rc -eq 0 && "$out" == *"downloading it again"* && "$(shasum -a 256 "$fx_cache/dxvk-2.6.1.tar.gz" | awk '{print $1}')" == "$fx_dxvk_sha" ]]; then
    ok "gaming install.sh replaces a cached archive that fails its SHA-256"
  else
    bad "gaming install.sh replaces a cached archive that fails its SHA-256 (rc=$rc)" "$out"
  fi

  FP_BAD="$TMP/gaming-sdk-mismatch"
  new_sdk "$FP_BAD"
  good_vkd3d_sha="$fx_vkd3d_sha"; fx_vkd3d_sha="$(printf '0%.0s' $(seq 1 64))"; fx_cache="$FX/cache-mismatch"
  out="$(gaming_install "$FP_BAD" 2>&1)"; rc=$?
  if [[ $rc -eq 1 && "$out" == *"SHA-256 mismatch"* && ! -e "$FP_BAD/apps" && ! -e "$fx_cache/vkd3d-proton-2.14.1.tar.zst" && -z "$(find "$fx_cache" -name '*.tmp')" ]]; then
    ok "gaming install.sh rejects an archive with the wrong SHA-256 before installing anything"
  else
    bad "gaming install.sh rejects an archive with the wrong SHA-256 before installing anything (rc=$rc)" "$out"
  fi

  # The Vulkan archives are verified before <prefix>/apps is touched, too.
  FP_BADVK="$TMP/gaming-sdk-vk-mismatch"
  new_sdk "$FP_BADVK"
  fx_vkd3d_sha="$good_vkd3d_sha"
  good_vk_loader_sha="$fx_vk_loader_sha"; fx_vk_loader_sha="$(printf '0%.0s' $(seq 1 64))"; fx_cache="$FX/cache-vk-mismatch"
  out="$(gaming_install "$FP_BADVK" 2>&1)"; rc=$?
  if [[ $rc -eq 1 && "$out" == *"Vulkan-Loader SHA-256 mismatch"* && ! -e "$FP_BADVK/apps" && -z "$(find "$fx_cache" -name '*.tmp')" && -z "$(ls -A "$FX/tmp")" ]]; then
    ok "gaming install.sh rejects a Vulkan-Loader archive with the wrong SHA-256 without touching <prefix>/apps"
  else
    bad "gaming install.sh rejects a Vulkan-Loader archive with the wrong SHA-256 without touching <prefix>/apps (rc=$rc)" "$out"
  fi
  fx_vk_loader_sha="$good_vk_loader_sha"; fx_cache="$FX/cache"
  fx_vkd3d_sha="$good_vkd3d_sha"; fx_cache="$FX/cache"

  expect_exit "gaming install.sh rejects a malformed MACRDNA_DXVK_SHA256 with exit 2" 2 \
    env MACRDNA_DXVK_SHA256=not-a-digest "$RECIPES/gaming/install.sh" --prefix "$FP" --dry-run
  expect_exit "gaming install.sh rejects a malformed MACRDNA_VULKAN_LOADER_SHA256 with exit 2" 2 \
    env MACRDNA_VULKAN_LOADER_SHA256=not-a-digest "$RECIPES/gaming/install.sh" --prefix "$FP" --dry-run
  expect_exit "gaming install.sh rejects a malformed MACRDNA_VULKAN_HEADERS_SHA256 with exit 2" 2 \
    env MACRDNA_VULKAN_HEADERS_SHA256=abc123 "$RECIPES/gaming/install.sh" --prefix "$FP" --dry-run
  expect_exit "gaming install.sh rejects a malformed Vulkan SHA-256 even with --no-vulkan-loader" 2 \
    env MACRDNA_VULKAN_LOADER_SHA256=not-a-digest "$RECIPES/gaming/install.sh" --prefix "$FP" --no-vulkan-loader --dry-run

  # Digests in upper case are normalized before they are compared.
  FP_UPPER="$TMP/gaming-sdk-upper"
  new_sdk "$FP_UPPER"
  fx_vk_headers_sha_lc="$fx_vk_headers_sha"; fx_vk_loader_sha_lc="$fx_vk_loader_sha"
  fx_vk_headers_sha="$(printf '%s' "$fx_vk_headers_sha" | tr 'a-f' 'A-F')"; fx_vk_loader_sha="$(printf '%s' "$fx_vk_loader_sha" | tr 'a-f' 'A-F')"
  out="$(gaming_install "$FP_UPPER" 2>&1)"; rc=$?
  if [[ $rc -eq 0 && "$out" == *"using cached vulkan-loader-$GAMING_VULKAN_VERSION.tar.gz"* && -f "$FP_UPPER/apps/gaming/lib/libvulkan.1.dylib" ]]; then
    ok "gaming install.sh accepts upper-case Vulkan archive digests"
  else
    bad "gaming install.sh accepts upper-case Vulkan archive digests (rc=$rc)" "$out"
  fi
  fx_vk_headers_sha="$fx_vk_headers_sha_lc"; fx_vk_loader_sha="$fx_vk_loader_sha_lc"

  # --dry-run lists the Vulkan loader plan, with the pinned release and digests by default.
  out="$("$RECIPES/gaming/install.sh" --prefix "$FP" --dry-run 2>&1)"; rc=$?
  if [[ $rc -eq 0 && "$out" == *"vulkan-headers"*"v$GAMING_VULKAN_VERSION"*"Vulkan-Headers/archive/refs/tags/vulkan-sdk-$GAMING_VULKAN_VERSION.tar.gz"* &&
        "$out" == *"vulkan-loader"*"v$GAMING_VULKAN_VERSION"*"Vulkan-Loader/archive/refs/tags/vulkan-sdk-$GAMING_VULKAN_VERSION.tar.gz"* &&
        "$out" == *"sha256 $GAMING_VULKAN_HEADERS_SHA256"* && "$out" == *"sha256 $GAMING_VULKAN_LOADER_SHA256"* &&
        "$out" == *"install lib:  $FP/apps/gaming/lib/libvulkan.1.dylib"* ]]; then
    ok "gaming install.sh --dry-run prints the pinned Vulkan-Headers and Vulkan-Loader plan"
  else
    bad "gaming install.sh --dry-run prints the pinned Vulkan-Headers and Vulkan-Loader plan (rc=$rc)" "$out"
  fi
  out="$("$RECIPES/gaming/install.sh" --prefix "$FP" --no-vulkan-loader --dry-run 2>&1)"; rc=$?
  if [[ $rc -eq 0 && "$out" != *vulkan-loader* && "$out" != *"install lib"* ]]; then ok "gaming install.sh --dry-run --no-vulkan-loader leaves the Vulkan loader out of the plan"; else bad "gaming install.sh --dry-run --no-vulkan-loader leaves the Vulkan loader out of the plan (rc=$rc)" "$out"; fi

  # zstd lives in Homebrew's directories, which install.sh appends to PATH: check the
  # missing-tool paths with a copy that leaves PATH alone and a PATH without zstd.
  mkdir -p "$TMP/no-brew-gaming"
  for bf in "$RECIPES/gaming"/bench*; do ln -sf "$bf" "$TMP/no-brew-gaming/"; done
  NO_BREW_PATH="$TMP/no-brew-gaming/install.sh"
  sed '/^export PATH=/d' "$RECIPES/gaming/install.sh" > "$NO_BREW_PATH"
  if ! PATH=/usr/bin:/bin command -v zstd >/dev/null 2>&1; then
    FP_NOZSTD="$TMP/gaming-sdk-no-zstd"
    new_sdk "$FP_NOZSTD"
    out="$(PATH=/usr/bin:/bin "$BASH" "$NO_BREW_PATH" --prefix "$FP_NOZSTD" 2>&1)"; rc=$?
    if [[ $rc -eq 1 && "$out" == *"zstd"* && ! -e "$FP_NOZSTD/apps" ]]; then
      ok "gaming install.sh without zstd fails before touching <prefix>/apps/gaming"
    else
      bad "gaming install.sh without zstd fails before touching <prefix>/apps/gaming (rc=$rc)" "$out"
    fi
    out="$(PATH=/usr/bin:/bin "$BASH" "$NO_BREW_PATH" --prefix "$FP_NOZSTD" --dry-run 2>&1)"; rc=$?
    if [[ $rc -eq 0 && "$out" == *"warning"*"zstd"* ]]; then ok "gaming install.sh --dry-run only warns about a missing zstd"; else bad "gaming install.sh --dry-run only warns about a missing zstd (rc=$rc)" "$out"; fi
  else
    skip "gaming install.sh without zstd (zstd is on the system PATH)"
  fi

  # --no-vulkan-loader builds nothing and fetches no Vulkan archive; a missing cmake is
  # fatal only when the loader is built.
  FP_NOVK="$TMP/gaming-sdk-no-vulkan"
  new_sdk "$FP_NOVK"
  rm -rf "$FX/cache-novk"
  fx_cache="$FX/cache-novk"
  out="$(gaming_install "$FP_NOVK" --no-vulkan-loader 2>&1)"; rc=$?
  if [[ $rc -eq 0 && -x "$FP_NOVK/apps/gaming/bin/macrdna-wine" && ! -e "$FP_NOVK/apps/gaming/lib" && "$out" != *"Vulkan"* && ! -e "$fx_cache/vulkan-loader-$GAMING_VULKAN_VERSION.tar.gz" ]]; then
    ok "gaming install.sh --no-vulkan-loader skips building and fetching the Vulkan loader"
  else
    bad "gaming install.sh --no-vulkan-loader skips building and fetching the Vulkan loader (rc=$rc)" "$out"
  fi
  fx_cache="$FX/cache"

  # --no-vulkan-loader removes a loader staged by an earlier install, so it cannot keep
  # shadowing the system and SDK loaders.
  FP_STALE="$TMP/gaming-sdk-stale-loader"
  new_sdk "$FP_STALE"
  out="$(gaming_install "$FP_STALE" 2>&1)"; rc=$?
  if [[ $rc -eq 0 && -f "$FP_STALE/apps/gaming/lib/libvulkan.1.dylib" && -L "$FP_STALE/apps/gaming/lib/libvulkan.dylib" ]]; then
    out="$(gaming_install "$FP_STALE" --no-vulkan-loader 2>&1)"; rc=$?
    if [[ $rc -eq 0 && ! -e "$FP_STALE/apps/gaming/lib/libvulkan.1.dylib" && ! -e "$FP_STALE/apps/gaming/lib/libvulkan.dylib" && ! -L "$FP_STALE/apps/gaming/lib/libvulkan.dylib" &&
          -x "$FP_STALE/apps/gaming/bin/macrdna-wine" ]]; then
      ok "gaming install.sh --no-vulkan-loader removes a previously staged libvulkan.1.dylib and libvulkan.dylib"
    else
      bad "gaming install.sh --no-vulkan-loader removes a previously staged libvulkan.1.dylib and libvulkan.dylib (rc=$rc)" "$out
$(ls -la "$FP_STALE/apps/gaming/lib" 2>&1)"
    fi
  else
    bad "gaming install.sh --no-vulkan-loader removes a previously staged libvulkan.1.dylib and libvulkan.dylib (setup install rc=$rc)" "$out"
  fi

  # A Vulkan loader that fails to build leaves <prefix>/apps untouched on a fresh prefix and
  # an existing installation intact on a reconfigure.
  mkdir -p "$FX/src-broken"; rm -rf "$FX/src-broken/Vulkan-Loader-stub"
  cp -R "$FX/src/Vulkan-Loader-stub" "$FX/src-broken/Vulkan-Loader-stub"
  printf 'cmake_minimum_required(VERSION 3.10)\nproject(BrokenLoader C)\nmessage(FATAL_ERROR "stub Vulkan-Loader is broken")\n' \
    > "$FX/src-broken/Vulkan-Loader-stub/CMakeLists.txt"
  COPYFILE_DISABLE=1 tar -czf "$FX/vulkan-loader-broken.tar.gz" -C "$FX/src-broken" Vulkan-Loader-stub
  good_vk_loader_url="$fx_vk_loader_url"; good_vk_loader_sha="$fx_vk_loader_sha"
  fx_vk_loader_url="file://$FX/vulkan-loader-broken.tar.gz"
  fx_vk_loader_sha="$(shasum -a 256 "$FX/vulkan-loader-broken.tar.gz" | awk '{print $1}')"
  fx_cache="$FX/cache-broken-loader"; rm -rf "$fx_cache"
  FP_BROKEN="$TMP/gaming-sdk-broken-loader"
  new_sdk "$FP_BROKEN"
  out="$(gaming_install "$FP_BROKEN" 2>&1)"; rc=$?
  if [[ $rc -eq 1 && "$out" == *"could not configure Vulkan-Loader"* && ! -e "$FP_BROKEN/apps" && -z "$(ls -A "$FX/tmp")" ]]; then
    ok "gaming install.sh leaves <prefix>/apps untouched when the Vulkan loader build fails"
  else
    bad "gaming install.sh leaves <prefix>/apps untouched when the Vulkan loader build fails (rc=$rc)" "$out"
  fi
  # Reconfigure over a good installation whose DLLs differ from the new archives.
  fx_vk_loader_url="$good_vk_loader_url"; fx_vk_loader_sha="$good_vk_loader_sha"
  fx_cache="$FX/cache-broken-loader-good"; rm -rf "$fx_cache"
  FP_KEEP="$TMP/gaming-sdk-keep-install"
  new_sdk "$FP_KEEP"
  out="$(gaming_install "$FP_KEEP" 2>&1)"; rc=$?
  if [[ $rc -eq 0 ]]; then
    printf 'marker\n' > "$FP_KEEP/apps/gaming/dlls/dxvk/x64/d3d11.dll"
    keep_before="$(cd "$FP_KEEP/apps" && find . \( -type f -o -type l \) -exec shasum {} + | sort; readlink gaming/lib/libvulkan.dylib)"
    fx_vk_loader_url="file://$FX/vulkan-loader-broken.tar.gz"
    fx_vk_loader_sha="$(shasum -a 256 "$FX/vulkan-loader-broken.tar.gz" | awk '{print $1}')"
    out="$(gaming_install "$FP_KEEP" --reconfigure 2>&1)"; rc=$?
    keep_after="$(cd "$FP_KEEP/apps" && find . \( -type f -o -type l \) -exec shasum {} + | sort; readlink gaming/lib/libvulkan.dylib)"
    if [[ $rc -eq 1 && "$out" == *"could not configure Vulkan-Loader"* && "$keep_before" == "$keep_after" &&
          "$(cat "$FP_KEEP/apps/gaming/dlls/dxvk/x64/d3d11.dll")" == marker && -z "$(ls -A "$FX/tmp")" ]]; then
      ok "gaming install.sh leaves an existing installation intact when the Vulkan loader build fails on reconfigure"
    else
      bad "gaming install.sh leaves an existing installation intact when the Vulkan loader build fails on reconfigure (rc=$rc)" "$out"
    fi
  else
    bad "gaming install.sh leaves an existing installation intact when the Vulkan loader build fails on reconfigure (setup install rc=$rc)" "$out"
  fi
  fx_vk_loader_url="$good_vk_loader_url"; fx_vk_loader_sha="$good_vk_loader_sha"; fx_cache="$FX/cache"
  if ! PATH=/usr/bin:/bin command -v cmake >/dev/null 2>&1 && ! PATH=/usr/bin:/bin command -v zstd >/dev/null 2>&1; then
    mkdir -p "$FX/zstd-bin"; ln -sf "$(command -v zstd)" "$FX/zstd-bin/zstd"
    FP_NOCMAKE="$TMP/gaming-sdk-no-cmake"
    new_sdk "$FP_NOCMAKE"
    out="$(PATH="$FX/zstd-bin:/usr/bin:/bin" GAMING_INSTALL_SCRIPT="$NO_BREW_PATH" gaming_install "$FP_NOCMAKE" 2>&1)"; rc=$?
    if [[ $rc -eq 1 && "$out" == *"cmake"* && ! -e "$FP_NOCMAKE/apps" ]]; then
      ok "gaming install.sh without cmake fails before touching <prefix>/apps/gaming"
    else
      bad "gaming install.sh without cmake fails before touching <prefix>/apps/gaming (rc=$rc)" "$out"
    fi
    out="$(PATH="$FX/zstd-bin:/usr/bin:/bin" GAMING_INSTALL_SCRIPT="$NO_BREW_PATH" gaming_install "$FP_NOCMAKE" --no-vulkan-loader 2>&1)"; rc=$?
    if [[ $rc -eq 0 && -x "$FP_NOCMAKE/apps/gaming/bin/macrdna-wine" ]]; then ok "gaming install.sh --no-vulkan-loader does not need cmake"; else bad "gaming install.sh --no-vulkan-loader does not need cmake (rc=$rc)" "$out"; fi
  else
    skip "gaming install.sh without cmake (cmake or zstd is on the system PATH)"
  fi

  # Stand-ins: `macrdna exec <runtime> -- <command...>` runs the command, and Wine records
  # how it was started (wineboot -u creates the prefix skeleton).
  cat > "$FP/bin/macrdna" <<'EOF'
#!/usr/bin/env bash
[[ "${1:-}" == exec ]] || exit 64
shift 3   # exec <runtime> --
exec "$@"
EOF
  cat > "$FX/wine" <<'EOF'
#!/usr/bin/env bash
if [[ "${1:-}" == wineboot ]]; then
  echo "$*" >> "${STUB_WINE_LOG:?}"
  mkdir -p "$WINEPREFIX/drive_c/windows/system32" "$WINEPREFIX/drive_c/windows/syswow64"
  exit 0
fi
printf '%s\n' "$@" > "${STUB_WINE_ARGS:?}"
printf 'WINEPREFIX=%s\nWINEDLLOVERRIDES=%s\n' "${WINEPREFIX-}" "${WINEDLLOVERRIDES-}" >> "$STUB_WINE_ARGS"
EOF
  chmod +x "$FP/bin/macrdna" "$FX/wine"
  export STUB_WINE_LOG="$FX/wine.log" STUB_WINE_ARGS="$FX/wine.args"
  OVERRIDES="d3d8,d3d9,d3d10core,d3d11,d3d12,d3d12core,dxgi=n,b"
  # wine_run <run.sh args...>: run.sh under /bin/bash against the installed fixture SDK.
  wine_run() { /bin/bash "$GAMING_RUN" --prefix "$FP" --wine "$FX/wine" "$@"; }

  BOTTLE="$TMP/Games/new bottle"
  rm -f "$STUB_WINE_LOG" "$STUB_WINE_ARGS"
  out="$(wine_run --bottle "$BOTTLE" game.exe -windowed 2>&1)"; rc=$?
  expected="game.exe
-windowed
WINEPREFIX=$BOTTLE
WINEDLLOVERRIDES=$OVERRIDES"
  if [[ $rc -eq 0 && "$(cat "$STUB_WINE_ARGS" 2>/dev/null)" == "$expected" ]]; then
    ok "gaming run.sh starts Wine through macrdna-wine with the bottle and the DLL overrides"
  else
    bad "gaming run.sh starts Wine through macrdna-wine with the bottle and the DLL overrides (rc=$rc)" "$out
$(cat "$STUB_WINE_ARGS" 2>/dev/null)"
  fi
  if [[ "$(cat "$STUB_WINE_LOG" 2>/dev/null)" == "wineboot -u" ]]; then ok "macrdna-wine initializes a new --bottle prefix with wineboot -u"; else bad "macrdna-wine initializes a new --bottle prefix with wineboot -u" "$(cat "$STUB_WINE_LOG" 2>/dev/null)"; fi
  sys32="$BOTTLE/drive_c/windows/system32"; syswow64="$BOTTLE/drive_c/windows/syswow64"
  if [[ "$(cat "$sys32/d3d11.dll" "$sys32/dxgi.dll" "$sys32/d3d12.dll" "$sys32/d3d12core.dll" 2>/dev/null)" == "dxvk-x64-d3d11
dxvk-x64-dxgi
vkd3d-x64-d3d12
vkd3d-x64-d3d12core" ]]; then ok "macrdna-wine stages the 64-bit DLLs into system32"; else bad "macrdna-wine stages the 64-bit DLLs into system32"; fi
  if [[ "$(cat "$syswow64/d3d11.dll" "$syswow64/dxgi.dll" "$syswow64/d3d12.dll" "$syswow64/d3d12core.dll" 2>/dev/null)" == "dxvk-x32-d3d11
dxvk-x32-dxgi
vkd3d-x86-d3d12
vkd3d-x86-d3d12core" ]]; then ok "macrdna-wine stages the 32-bit DLLs into syswow64"; else bad "macrdna-wine stages the 32-bit DLLs into syswow64"; fi

  out="$(wine_run --bottle "$BOTTLE" game.exe 2>&1)"; rc=$?
  if [[ $rc -eq 0 && "$(grep -c . "$STUB_WINE_LOG")" -eq 1 ]]; then ok "macrdna-wine leaves an existing prefix alone"; else bad "macrdna-wine leaves an existing prefix alone (rc=$rc)" "$out"; fi

  out="$(WINEDLLOVERRIDES=mscoree=d wine_run --bottle "$BOTTLE" game.exe 2>&1)"; rc=$?
  if [[ $rc -eq 0 && "$(sed -n 's/^WINEDLLOVERRIDES=//p' "$STUB_WINE_ARGS")" == "mscoree=d;$OVERRIDES" ]]; then ok "macrdna-wine keeps the caller's WINEDLLOVERRIDES"; else bad "macrdna-wine keeps the caller's WINEDLLOVERRIDES (rc=$rc)" "$out"; fi

  BOTTLE_64="$TMP/Games/system32-only"
  mkdir -p "$BOTTLE_64/drive_c/windows/system32"
  out="$(wine_run --bottle "$BOTTLE_64" game.exe 2>&1)"; rc=$?
  if [[ $rc -eq 0 && -f "$BOTTLE_64/drive_c/windows/system32/d3d11.dll" && ! -e "$BOTTLE_64/drive_c/windows/syswow64" ]]; then ok "macrdna-wine skips syswow64 when the prefix has none"; else bad "macrdna-wine skips syswow64 when the prefix has none (rc=$rc)" "$out"; fi

  rm -f "$STUB_WINE_LOG" "$STUB_WINE_ARGS"
  out="$(wine_run game.exe 2>&1)"; rc=$?
  if [[ $rc -eq 0 && ! -e "$HOME/.wine" && ! -e "$STUB_WINE_LOG" && -f "$STUB_WINE_ARGS" ]]; then ok "macrdna-wine does not create the default ~/.wine prefix"; else bad "macrdna-wine does not create the default ~/.wine prefix (rc=$rc)" "$out"; fi
  mkdir -p "$HOME/.wine/drive_c/windows/system32"
  out="$(wine_run game.exe 2>&1)"; rc=$?
  if [[ $rc -eq 0 && -f "$HOME/.wine/drive_c/windows/system32/d3d11.dll" ]]; then ok "macrdna-wine stages DLLs into an existing default prefix"; else bad "macrdna-wine stages DLLs into an existing default prefix (rc=$rc)" "$out"; fi
  rm -rf "$HOME/.wine"

  mkdir -p "$FX/pathbin"; cp "$FX/wine" "$FX/pathbin/wine64"
  rm -f "$STUB_WINE_ARGS"
  out="$(PATH="$FX/pathbin:$PATH" /bin/bash "$GAMING_RUN" --prefix "$FP" --wine wine64 game.exe 2>&1)"; rc=$?
  if [[ $rc -eq 0 && -f "$STUB_WINE_ARGS" ]]; then ok "macrdna-wine resolves a bare Wine name through PATH"; else bad "macrdna-wine resolves a bare Wine name through PATH (rc=$rc)" "$out"; fi
  out="$(/bin/bash "$GAMING_RUN" --prefix "$FP" --wine "$FX/no-such-wine" game.exe 2>&1)"; rc=$?
  if [[ $rc -eq 1 && "$out" == *"not found or not executable"* ]]; then ok "macrdna-wine fails cleanly when Wine is not executable"; else bad "macrdna-wine fails cleanly when Wine is not executable (rc=$rc)" "$out"; fi
  rm -f "$STUB_WINE_ARGS"
  out="$(MACRDNA_WINE_BIN="$FX/wine" /bin/bash "$FP/apps/gaming/bin/macrdna-wine" game.exe 2>&1)"; rc=$?
  if [[ $rc -eq 0 && "$(head -n 1 "$STUB_WINE_ARGS" 2>/dev/null)" == "game.exe" ]]; then ok "macrdna-wine runs under /bin/bash"; else bad "macrdna-wine runs under /bin/bash (rc=$rc)" "$out"; fi

  # CrossOver. Its `wine` ignores WINEPREFIX and discards WINEDLLOVERRIDES, takes the bottle
  # from --bottle (else $CX_BOTTLE, else "default") and the overrides from --dll, and only
  # the `cxbottle` beside it creates bottles. The stand-ins log each call on one line with
  # every argument in brackets, so the cases compare exact argument lists.
  CXB="$FX/CrossOver/bin"
  mkdir -p "$CXB"
  cat > "$CXB/wine" <<'EOF'
#!/usr/bin/env bash
{ printf 'wine'; printf ' [%s]' "$@"; printf '\n'; } >> "${STUB_CX_LOG:?}"
printf 'CX_GRAPHICS_BACKEND=%s CX_LIBVULKAN=%s\n' "${CX_GRAPHICS_BACKEND-}" "${CX_LIBVULKAN-}" >> "${STUB_CX_ENVLOG:-/dev/null}"
EOF
  cat > "$CXB/cxbottle" <<'EOF'
#!/usr/bin/env bash
{ printf 'cxbottle'; printf ' [%s]' "$@"; printf '\n'; } >> "${STUB_CX_LOG:?}"
[[ -z "${STUB_CXBOTTLE_FAIL:-}" ]] || exit 1
bottle=""
while (( $# )); do
  [[ "$1" != --bottle ]] || { bottle="$2"; shift; }
  shift
done
# Like the real tool, create a bottle only where no directory exists yet.
[[ ! -d "$bottle" ]] || { echo "the '$bottle' bottle already exists" >&2; exit 1; }
mkdir -p "$bottle/drive_c/windows/system32" "$bottle/drive_c/windows/syswow64"
: > "$bottle/system.reg"
EOF
  chmod +x "$CXB/wine" "$CXB/cxbottle"
  export STUB_CX_LOG="$FX/crossover.log"
  export STUB_CX_ENVLOG="$FX/crossover.env"
  # What macrdna-wine hands CrossOver with --env: the wined3d backend (the only one under
  # which CrossOver honors CX_LIBVULKAN) and the staged universal loader, each quoted for
  # CrossOver's shellwords.
  CX_LIB="$FP/apps/gaming/lib/libvulkan.1.dylib"
  CX_ENV_ARG="'CX_GRAPHICS_BACKEND=wined3d' 'CX_LIBVULKAN=$CX_LIB'"
  # cx_call <tool> [args...]: the line a stand-in logs for that call.
  cx_call() { printf '%s' "$1"; shift; printf ' [%s]' "$@"; printf '\n'; }
  # cx_launch [args...]: the installed launcher under the stock /bin/bash with the CrossOver
  # stand-in as Wine; the caller sets WINEPREFIX, CX_BOTTLE and CX_BOTTLE_PATH.
  cx_launch() { MACRDNA_WINE_BIN="$CXB/wine" /bin/bash "$FP/apps/gaming/bin/macrdna-wine" "$@"; }
  # cx_check <description> <exit code> <output> <expected log>: pass when the launcher
  # succeeded and the stand-ins logged exactly the expected calls.
  cx_check() {
    if [[ "$2" -eq 0 && "$(cat "$STUB_CX_LOG")" == "$4" ]]; then ok "$1"; else bad "$1 (rc=$2)" "$3
$(cat "$STUB_CX_LOG")"; fi
  }
  # cx_bottle_skeleton <dir>: a bottle that already exists.
  cx_bottle_skeleton() { mkdir -p "$1/drive_c/windows/system32" "$1/drive_c/windows/syswow64"; : > "$1/system.reg"; }
  # staged_dlls <bottle>: d3d11, dxgi, d3d12 and d3d12core from system32, then from syswow64.
  staged_dlls() {
    local dir
    for dir in system32 syswow64; do
      cat "$1/drive_c/windows/$dir/d3d11.dll" "$1/drive_c/windows/$dir/dxgi.dll" \
          "$1/drive_c/windows/$dir/d3d12.dll" "$1/drive_c/windows/$dir/d3d12core.dll" 2>/dev/null
    done
  }
  STAGED="dxvk-x64-d3d11
dxvk-x64-dxgi
vkd3d-x64-d3d12
vkd3d-x64-d3d12core
dxvk-x32-d3d11
dxvk-x32-dxgi
vkd3d-x86-d3d12
vkd3d-x86-d3d12core"

  # A new --bottle path becomes a CrossOver bottle through cxbottle, never wineboot.
  CX_NEW="$TMP/Games/cx new bottle"
  : > "$STUB_CX_LOG"
  out="$(WINEPREFIX="$CX_NEW" cx_launch game.exe -windowed 2>&1)"; rc=$?
  cx_check "macrdna-wine creates a new CrossOver bottle with cxbottle (never wineboot) and starts Wine with --bottle and --dll" "$rc" "$out" \
    "$(cx_call cxbottle --bottle "$CX_NEW" --create --template win10_64; cx_call wine --bottle "$CX_NEW" --dll "$OVERRIDES" --env "$CX_ENV_ARG" -- game.exe -windowed)"
  if [[ "$(staged_dlls "$CX_NEW")" == "$STAGED" ]]; then ok "macrdna-wine stages the 64-bit and 32-bit DLLs into a new CrossOver bottle"; else bad "macrdna-wine stages the 64-bit and 32-bit DLLs into a new CrossOver bottle"; fi

  : > "$STUB_CX_LOG"
  out="$(WINEPREFIX="$CX_NEW" cx_launch game.exe 2>&1)"; rc=$?
  cx_check "macrdna-wine leaves an existing CrossOver bottle alone" "$rc" "$out" \
    "$(cx_call wine --bottle "$CX_NEW" --dll "$OVERRIDES" --env "$CX_ENV_ARG" -- game.exe)"

  : > "$STUB_CX_LOG"
  out="$(WINEDLLOVERRIDES=mscoree=d WINEPREFIX="$CX_NEW" cx_launch game.exe 2>&1)"; rc=$?
  cx_check "macrdna-wine keeps the caller's WINEDLLOVERRIDES and hands them to CrossOver with --dll" "$rc" "$out" \
    "$(cx_call wine --bottle "$CX_NEW" --dll "mscoree=d;$OVERRIDES" --env "$CX_ENV_ARG" -- game.exe)"

  # cxbottle refuses any existing directory: an empty one is replaced, one with files is not touched.
  CX_EMPTY="$TMP/Games/empty dir"
  mkdir -p "$CX_EMPTY"
  : > "$STUB_CX_LOG"
  out="$(WINEPREFIX="$CX_EMPTY" cx_launch game.exe 2>&1)"; rc=$?
  cx_check "macrdna-wine turns an empty directory at the bottle path into a CrossOver bottle" "$rc" "$out" \
    "$(cx_call cxbottle --bottle "$CX_EMPTY" --create --template win10_64; cx_call wine --bottle "$CX_EMPTY" --dll "$OVERRIDES" --env "$CX_ENV_ARG" -- game.exe)"

  CX_FILES="$TMP/Games/not a bottle"
  mkdir -p "$CX_FILES"; echo keep > "$CX_FILES/save.dat"
  : > "$STUB_CX_LOG"
  out="$(WINEPREFIX="$CX_FILES" cx_launch game.exe 2>&1)"; rc=$?
  if [[ $rc -eq 1 && "$out" == *"not a CrossOver bottle"* && ! -s "$STUB_CX_LOG" && "$(cat "$CX_FILES/save.dat")" == keep ]]; then
    ok "macrdna-wine refuses to turn a directory with files into a CrossOver bottle"
  else
    bad "macrdna-wine refuses to turn a directory with files into a CrossOver bottle (rc=$rc)" "$out"
  fi

  : > "$STUB_CX_LOG"
  out="$(STUB_CXBOTTLE_FAIL=1 WINEPREFIX="$TMP/Games/failing" cx_launch game.exe 2>&1)"; rc=$?
  if [[ $rc -eq 1 && "$out" == *"could not create CrossOver bottle"* &&
        "$(cat "$STUB_CX_LOG")" == "$(cx_call cxbottle --bottle "$TMP/Games/failing" --create --template win10_64)" ]]; then
    ok "macrdna-wine stops without starting Wine when cxbottle fails"
  else
    bad "macrdna-wine stops without starting Wine when cxbottle fails (rc=$rc)" "$out
$(cat "$STUB_CX_LOG")"
  fi

  # An existing bottle is picked by name with CX_BOTTLE, found through CX_BOTTLE_PATH.
  CX_STORE="$TMP/cx-bottles"
  cx_bottle_skeleton "$CX_STORE/Steam"
  mkdir -p "$TMP/cx-no-bottles"
  : > "$STUB_CX_LOG"
  out="$(CX_BOTTLE=Steam CX_BOTTLE_PATH="$TMP/cx-no-bottles:$CX_STORE" cx_launch game.exe 2>&1)"; rc=$?
  cx_check "macrdna-wine runs the CrossOver bottle named by CX_BOTTLE, found through CX_BOTTLE_PATH" "$rc" "$out" \
    "$(cx_call wine --bottle Steam --dll "$OVERRIDES" --env "$CX_ENV_ARG" -- game.exe)"
  if [[ "$(staged_dlls "$CX_STORE/Steam")" == "$STAGED" ]]; then ok "macrdna-wine stages the DLLs into the bottle named by CX_BOTTLE"; else bad "macrdna-wine stages the DLLs into the bottle named by CX_BOTTLE"; fi

  : > "$STUB_CX_LOG"
  out="$(CX_BOTTLE="$CX_STORE/Steam" cx_launch game.exe 2>&1)"; rc=$?
  cx_check "macrdna-wine takes an absolute CX_BOTTLE as the bottle path" "$rc" "$out" \
    "$(cx_call wine --bottle "$CX_STORE/Steam" --dll "$OVERRIDES" --env "$CX_ENV_ARG" -- game.exe)"

  : > "$STUB_CX_LOG"
  out="$(WINEPREFIX="$CX_NEW" CX_BOTTLE=Steam CX_BOTTLE_PATH="$CX_STORE" cx_launch game.exe 2>&1)"; rc=$?
  cx_check "macrdna-wine prefers the --bottle path over CX_BOTTLE" "$rc" "$out" \
    "$(cx_call wine --bottle "$CX_NEW" --dll "$OVERRIDES" --env "$CX_ENV_ARG" -- game.exe)"

  : > "$STUB_CX_LOG"
  out="$(CX_BOTTLE=Missing CX_BOTTLE_PATH="$CX_STORE" cx_launch game.exe 2>&1)"; rc=$?
  if [[ $rc -eq 0 && "$out" == *"Missing"*"not staged"* && "$(cat "$STUB_CX_LOG")" == "$(cx_call wine --bottle Missing --env "$CX_ENV_ARG" -- game.exe)" ]]; then
    ok "macrdna-wine warns about a CX_BOTTLE it cannot find and leaves the launch to CrossOver"
  else
    bad "macrdna-wine warns about a CX_BOTTLE it cannot find and leaves the launch to CrossOver (rc=$rc)" "$out
$(cat "$STUB_CX_LOG")"
  fi

  # Without --bottle and CX_BOTTLE CrossOver uses its "default" bottle, a link to the bottle
  # that is the default; DLLs are staged into it only once it exists.
  CX_DEFAULT_TARGET="$TMP/cx-default-target"
  cx_bottle_skeleton "$CX_DEFAULT_TARGET"
  mkdir -p "$HOME/Library/Application Support/CrossOver/Bottles"
  ln -s "$CX_DEFAULT_TARGET" "$HOME/Library/Application Support/CrossOver/Bottles/default"
  : > "$STUB_CX_LOG"
  out="$(cx_launch game.exe 2>&1)"; rc=$?
  cx_check "macrdna-wine runs CrossOver's default bottle without --bottle" "$rc" "$out" \
    "$(cx_call wine --dll "$OVERRIDES" --env "$CX_ENV_ARG" -- game.exe)"
  if [[ "$(staged_dlls "$CX_DEFAULT_TARGET")" == "$STAGED" ]]; then ok "macrdna-wine stages the DLLs into CrossOver's default bottle"; else bad "macrdna-wine stages the DLLs into CrossOver's default bottle"; fi
  : > "$STUB_CX_LOG"
  out="$(CX_BOTTLE_PATH=":" cx_launch game.exe 2>&1)"; rc=$?
  cx_check "macrdna-wine falls back to the default CrossOver bottle dir when CX_BOTTLE_PATH has only empty entries" "$rc" "$out" \
    "$(cx_call wine --dll "$OVERRIDES" --env "$CX_ENV_ARG" -- game.exe)"
  rm -rf "$HOME/Library"
  : > "$STUB_CX_LOG"
  out="$(cx_launch game.exe 2>&1)"; rc=$?
  cx_check "macrdna-wine creates no bottle and leaves the launch to CrossOver when there is no default bottle" "$rc" "$out" \
    "$(cx_call wine --env "$CX_ENV_ARG" -- game.exe)"

  : > "$STUB_CX_LOG"
  out="$(cd "$TMP" && WINEPREFIX="Games/relative bottle" cx_launch game.exe 2>&1)"; rc=$?
  cx_check "macrdna-wine makes a relative WINEPREFIX an absolute CrossOver bottle path" "$rc" "$out" \
    "$(cx_call cxbottle --bottle "$TMP/Games/relative bottle" --create --template win10_64; cx_call wine --bottle "$TMP/Games/relative bottle" --dll "$OVERRIDES" --env "$CX_ENV_ARG" -- game.exe)"

  # The same through run.sh, whose --bottle sets WINEPREFIX.
  CX_VIA="$TMP/Games/cx via run.sh"
  : > "$STUB_CX_LOG"
  out="$(/bin/bash "$GAMING_RUN" --prefix "$FP" --wine "$CXB/wine" --bottle "$CX_VIA" game.exe 2>&1)"; rc=$?
  cx_check "gaming run --bottle --wine reaches CrossOver through macrdna-wine" "$rc" "$out" \
    "$(cx_call cxbottle --bottle "$CX_VIA" --create --template win10_64; cx_call wine --bottle "$CX_VIA" --dll "$OVERRIDES" --env "$CX_ENV_ARG" -- game.exe)"

  # --- CX_GRAPHICS_BACKEND and CX_LIBVULKAN ------------------------------------------------
  # cx_env_arg_of: the --env argument of the last wine call; cx_words <arg>: the words Perl's
  # shellwords (what CrossOver applies to --env) reads from it, one per line.
  cx_env_arg_of() { sed -n 's/.* \[--env\] \[\(.*\)\] \[--\].*/\1/p' "$STUB_CX_LOG" | tail -n 1; }
  cx_words() { perl -MText::ParseWords=shellwords -e 'print "$_\n" for shellwords($ARGV[0])' "$1"; }
  # cx_launch_at <launcher> <wine> [args...]
  cx_launch_at() { local launcher="$1" wine="$2"; shift 2; MACRDNA_WINE_BIN="$wine" /bin/bash "$launcher" "$@"; }

  : > "$STUB_CX_LOG"; : > "$STUB_CX_ENVLOG"
  out="$(WINEPREFIX="$CX_NEW" cx_launch game.exe 2>&1)"; rc=$?
  if [[ $rc -eq 0 && "$(cx_words "$(cx_env_arg_of)")" == "CX_GRAPHICS_BACKEND=wined3d
CX_LIBVULKAN=$CX_LIB" && "$(cat "$STUB_CX_ENVLOG")" == "CX_GRAPHICS_BACKEND=wined3d CX_LIBVULKAN=$CX_LIB" && "$out" != *warning* ]]; then
    ok "macrdna-wine passes CX_GRAPHICS_BACKEND=wined3d and the staged universal CX_LIBVULKAN to CrossOver with --env, and exports them"
  else
    bad "macrdna-wine passes CX_GRAPHICS_BACKEND=wined3d and the staged universal CX_LIBVULKAN to CrossOver with --env, and exports them (rc=$rc)" "$out
$(cat "$STUB_CX_LOG" "$STUB_CX_ENVLOG")"
  fi

  # A staged loader under a prefix with spaces and quotes survives the shellwords round trip.
  FP_ODD="$TMP/odd 'quoted' prefix"
  mkdir -p "$FP_ODD/apps"; cp -R "$FP/apps/gaming" "$FP_ODD/apps/gaming"
  : > "$STUB_CX_LOG"
  out="$(WINEPREFIX="$CX_NEW" cx_launch_at "$FP_ODD/apps/gaming/bin/macrdna-wine" "$CXB/wine" game.exe 2>&1)"; rc=$?
  if [[ $rc -eq 0 && "$(cx_words "$(cx_env_arg_of)")" == "CX_GRAPHICS_BACKEND=wined3d
CX_LIBVULKAN=$FP_ODD/apps/gaming/lib/libvulkan.1.dylib" ]]; then
    ok "macrdna-wine quotes a CX_LIBVULKAN path with spaces and quotes for shellwords"
  else
    bad "macrdna-wine quotes a CX_LIBVULKAN path with spaces and quotes for shellwords (rc=$rc)" "$out
$(cat "$STUB_CX_LOG")"
  fi

  # Backslashes and single quotes outside the quoted word are escaped for shellwords: a
  # staged loader under a prefix with `\'` in its name, and a caller's CX_LIBVULKAN that
  # ends in a backslash.
  FP_BS="$TMP/back\\slash\\'q"
  mkdir -p "$FP_BS/apps"; cp -R "$FP/apps/gaming" "$FP_BS/apps/gaming"
  : > "$STUB_CX_LOG"
  out="$(WINEPREFIX="$CX_NEW" cx_launch_at "$FP_BS/apps/gaming/bin/macrdna-wine" "$CXB/wine" game.exe 2>&1)"; rc=$?
  if [[ $rc -eq 0 && "$(cx_words "$(cx_env_arg_of)")" == "CX_GRAPHICS_BACKEND=wined3d
CX_LIBVULKAN=$FP_BS/apps/gaming/lib/libvulkan.1.dylib" ]]; then
    ok "macrdna-wine quotes a CX_LIBVULKAN path with a backslash and a single quote for shellwords"
  else
    bad "macrdna-wine quotes a CX_LIBVULKAN path with a backslash and a single quote for shellwords (rc=$rc)" "$out
$(cat "$STUB_CX_LOG")"
  fi
  TRAIL_LIB="$TMP/trailing \\' lib\\"
  : > "$STUB_CX_LOG"
  out="$(CX_LIBVULKAN="$TRAIL_LIB" WINEPREFIX="$CX_NEW" cx_launch game.exe 2>&1)"; rc=$?
  if [[ $rc -eq 0 && "$(cx_words "$(cx_env_arg_of)")" == "CX_GRAPHICS_BACKEND=wined3d
CX_LIBVULKAN=$TRAIL_LIB" ]]; then
    ok "macrdna-wine quotes a CX_LIBVULKAN path ending in a backslash for shellwords"
  else
    bad "macrdna-wine quotes a CX_LIBVULKAN path ending in a backslash for shellwords (rc=$rc)" "$out
$(cat "$STUB_CX_LOG")"
  fi

  # The caller's settings win over the defaults.
  : > "$STUB_CX_LOG"; : > "$STUB_CX_ENVLOG"
  out="$(CX_GRAPHICS_BACKEND=d3dmetal WINEPREFIX="$CX_NEW" cx_launch game.exe 2>&1)"; rc=$?
  if [[ $rc -eq 0 && "$(cx_env_arg_of)" == "'CX_GRAPHICS_BACKEND=d3dmetal' 'CX_LIBVULKAN=$CX_LIB'" &&
        "$(cat "$STUB_CX_ENVLOG")" == "CX_GRAPHICS_BACKEND=d3dmetal CX_LIBVULKAN=$CX_LIB" ]]; then
    ok "macrdna-wine keeps the caller's CX_GRAPHICS_BACKEND"
  else
    bad "macrdna-wine keeps the caller's CX_GRAPHICS_BACKEND (rc=$rc)" "$out
$(cat "$STUB_CX_LOG" "$STUB_CX_ENVLOG")"
  fi

  : > "$STUB_CX_LOG"; : > "$STUB_CX_ENVLOG"
  out="$(CX_GRAPHICS_BACKEND=dxvk WINEPREFIX="$CX_NEW" cx_launch game.exe 2>&1)"; rc=$?
  if [[ $rc -eq 0 && "$(cx_env_arg_of)" == "'CX_GRAPHICS_BACKEND=dxvk' 'CX_LIBVULKAN=$CX_LIB'" &&
        "$(cat "$STUB_CX_ENVLOG")" == "CX_GRAPHICS_BACKEND=dxvk CX_LIBVULKAN=$CX_LIB" ]]; then
    ok "macrdna-wine keeps a caller's CX_GRAPHICS_BACKEND=dxvk over the wined3d default"
  else
    bad "macrdna-wine keeps a caller's CX_GRAPHICS_BACKEND=dxvk over the wined3d default (rc=$rc)" "$out
$(cat "$STUB_CX_LOG" "$STUB_CX_ENVLOG")"
  fi

  CALLER_LIB="$TMP/caller lib's dir/libvulkan.1.dylib"
  : > "$STUB_CX_LOG"; : > "$STUB_CX_ENVLOG"
  out="$(CX_LIBVULKAN="$CALLER_LIB" WINEPREFIX="$CX_NEW" cx_launch game.exe 2>&1)"; rc=$?
  if [[ $rc -eq 0 && "$(cx_words "$(cx_env_arg_of)")" == "CX_GRAPHICS_BACKEND=wined3d
CX_LIBVULKAN=$CALLER_LIB" && "$(cat "$STUB_CX_ENVLOG")" == "CX_GRAPHICS_BACKEND=wined3d CX_LIBVULKAN=$CALLER_LIB" && "$out" != *warning* ]]; then
    ok "macrdna-wine keeps the caller's CX_LIBVULKAN"
  else
    bad "macrdna-wine keeps the caller's CX_LIBVULKAN (rc=$rc)" "$out
$(cat "$STUB_CX_LOG" "$STUB_CX_ENVLOG")"
  fi

  : > "$STUB_CX_LOG"
  out="$(CX_ENV="CX_FOO=1 CX_GRAPHICS_BACKEND=d3dmetal" WINEPREFIX="$CX_NEW" cx_launch game.exe 2>&1)"; rc=$?
  if [[ $rc -eq 0 && "$(cx_env_arg_of)" == "$CX_ENV_ARG CX_FOO=1 CX_GRAPHICS_BACKEND=d3dmetal" &&
        "$(cx_words "$(cx_env_arg_of)")" == "CX_GRAPHICS_BACKEND=wined3d
CX_LIBVULKAN=$CX_LIB
CX_FOO=1
CX_GRAPHICS_BACKEND=d3dmetal" ]]; then
    ok "macrdna-wine appends the caller's CX_ENV last so it overrides the defaults"
  else
    bad "macrdna-wine appends the caller's CX_ENV last so it overrides the defaults (rc=$rc)" "$out
$(cat "$STUB_CX_LOG")"
  fi

  # Without a staged loader (--no-vulkan-loader) the launcher looks elsewhere and warns when
  # it finds no loader with the architecture of CrossOver's wineloader. A host loader with an
  # x86_64 slice would be picked up, so that case is left to hosts without one.
  host_x86_loader=0
  for cand in /usr/local/lib/libvulkan.1.dylib /opt/homebrew/lib/libvulkan.1.dylib; do
    if [[ -f "$cand" ]]; then
      case " $(lipo -archs "$cand" 2>/dev/null) " in *" x86_64 "*) host_x86_loader=1 ;; esac
    fi
  done
  NOVK_LAUNCHER="$FP_NOVK/apps/gaming/bin/macrdna-wine"
  if (( host_x86_loader )); then
    skip "macrdna-wine warns when no x86_64 Khronos loader is found (the host has an x86_64 libvulkan.1.dylib)"
  else
    : > "$STUB_CX_LOG"; : > "$STUB_CX_ENVLOG"
    out="$(WINEPREFIX="$CX_NEW" cx_launch_at "$NOVK_LAUNCHER" "$CXB/wine" game.exe 2>&1)"; rc=$?
    if [[ $rc -eq 0 && "$out" == *"no x86_64 Khronos libvulkan.1.dylib found"*"MoltenVK"*"macrdna app install gaming"*"CX_LIBVULKAN"* &&
          "$(cx_env_arg_of)" == "'CX_GRAPHICS_BACKEND=wined3d'" && "$(cat "$STUB_CX_ENVLOG")" == "CX_GRAPHICS_BACKEND=wined3d CX_LIBVULKAN=" ]]; then
      ok "macrdna-wine warns that CrossOver falls back to MoltenVK when no x86_64 Khronos loader is found"
    else
      bad "macrdna-wine warns that CrossOver falls back to MoltenVK when no x86_64 Khronos loader is found (rc=$rc)" "$out
$(cat "$STUB_CX_LOG" "$STUB_CX_ENVLOG")"
    fi
  fi

  # Standard Wine (no cxbottle beside it) finds the staged loader through
  # DYLD_FALLBACK_LIBRARY_PATH. A compiled probe reports the variable it was started with:
  # a script would go through /usr/bin/env, which drops DYLD_* variables.
  cat > "$FX/dyld-probe.c" <<'EOF'
#include <stdio.h>
#include <stdlib.h>
int main(void) {
  const char *out = getenv("STUB_WINE_DYLD");
  const char *value = getenv("DYLD_FALLBACK_LIBRARY_PATH");
  FILE *f = out ? fopen(out, "w") : NULL;
  if (!f) return 1;
  fprintf(f, "%s\n", value ? value : "");
  fclose(f);
  return 0;
}
EOF
  mkdir -p "$FX/probe"
  if cc -o "$FX/probe/wine" "$FX/dyld-probe.c" 2>/dev/null; then
    export STUB_WINE_DYLD="$FX/wine.dyld"
    out="$(cx_launch_at "$FP/apps/gaming/bin/macrdna-wine" "$FX/probe/wine" game.exe 2>&1)"; rc=$?
    if [[ $rc -eq 0 && "$(cat "$STUB_WINE_DYLD")" == "$FP/apps/gaming/lib" ]]; then
      ok "macrdna-wine puts the staged lib directory in DYLD_FALLBACK_LIBRARY_PATH for standard Wine"
    else
      bad "macrdna-wine puts the staged lib directory in DYLD_FALLBACK_LIBRARY_PATH for standard Wine (rc=$rc)" "$out
$(cat "$STUB_WINE_DYLD" 2>/dev/null)"
    fi
    out="$(cx_launch_at "$NOVK_LAUNCHER" "$FX/probe/wine" game.exe 2>&1)"; rc=$?
    if [[ $rc -eq 0 && -z "$(cat "$STUB_WINE_DYLD")" ]]; then
      ok "macrdna-wine leaves DYLD_FALLBACK_LIBRARY_PATH alone for standard Wine without a staged loader"
    else
      bad "macrdna-wine leaves DYLD_FALLBACK_LIBRARY_PATH alone for standard Wine without a staged loader (rc=$rc)" "$out
$(cat "$STUB_WINE_DYLD" 2>/dev/null)"
    fi
    unset STUB_WINE_DYLD
  else
    skip "macrdna-wine DYLD_FALLBACK_LIBRARY_PATH for standard Wine (the probe did not compile)"
  fi

  # An arm64-only libvulkan.1.dylib in the lib directory serves an arm64 wineloader but is
  # skipped for an x86_64 one; a universal loader serves both.
  printf 'int main(void) { return 0; }\n' > "$FX/wineloader.c"
  mkdir -p "$FX/CrossOverX86/bin" "$FX/CrossOverArm/bin" "$FX/NovkLib"
  cp "$CXB/wine" "$CXB/cxbottle" "$FX/CrossOverX86/bin/"; cp "$CXB/wine" "$CXB/cxbottle" "$FX/CrossOverArm/bin/"
  mkdir -p "$FP_NOVK/apps/gaming/lib"
  if cc -arch x86_64 -o "$FX/CrossOverX86/bin/wineloader" "$FX/wineloader.c" 2>/dev/null &&
     cc -arch arm64 -o "$FX/CrossOverArm/bin/wineloader" "$FX/wineloader.c" 2>/dev/null &&
     cc -arch arm64 -dynamiclib -o "$FP_NOVK/apps/gaming/lib/libvulkan.1.dylib" "$FX/src/Vulkan-Loader-stub/loader/stub.c" 2>/dev/null; then
    NOVK_LIB="$FP_NOVK/apps/gaming/lib/libvulkan.1.dylib"
    if (( host_x86_loader )); then
      skip "macrdna-wine skips an arm64-only libvulkan.1.dylib for an x86_64 wineloader (the host has an x86_64 libvulkan.1.dylib)"
    else
      : > "$STUB_CX_LOG"
      out="$(WINEPREFIX="$CX_NEW" cx_launch_at "$NOVK_LAUNCHER" "$FX/CrossOverX86/bin/wine" game.exe 2>&1)"; rc=$?
      if [[ $rc -eq 0 && "$out" == *"no x86_64 Khronos libvulkan.1.dylib found"* && "$(cx_env_arg_of)" == "'CX_GRAPHICS_BACKEND=wined3d'" ]]; then
        ok "macrdna-wine skips an arm64-only libvulkan.1.dylib for an x86_64 wineloader"
      else
        bad "macrdna-wine skips an arm64-only libvulkan.1.dylib for an x86_64 wineloader (rc=$rc)" "$out
$(cat "$STUB_CX_LOG")"
      fi
    fi
    : > "$STUB_CX_LOG"
    out="$(WINEPREFIX="$CX_NEW" cx_launch_at "$NOVK_LAUNCHER" "$FX/CrossOverArm/bin/wine" game.exe 2>&1)"; rc=$?
    if [[ $rc -eq 0 && "$out" != *warning* && "$(cx_env_arg_of)" == "'CX_GRAPHICS_BACKEND=wined3d' 'CX_LIBVULKAN=$NOVK_LIB'" ]]; then
      ok "macrdna-wine uses an arm64 libvulkan.1.dylib for an arm64 wineloader"
    else
      bad "macrdna-wine uses an arm64 libvulkan.1.dylib for an arm64 wineloader (rc=$rc)" "$out
$(cat "$STUB_CX_LOG")"
    fi
    for cx_arch_dir in CrossOverX86 CrossOverArm; do
      : > "$STUB_CX_LOG"
      out="$(WINEPREFIX="$CX_NEW" cx_launch_at "$FP/apps/gaming/bin/macrdna-wine" "$FX/$cx_arch_dir/bin/wine" game.exe 2>&1)"; rc=$?
      if [[ $rc -eq 0 && "$out" != *warning* && "$(cx_env_arg_of)" == "$CX_ENV_ARG" ]]; then
        ok "macrdna-wine uses the staged universal libvulkan.1.dylib for the $cx_arch_dir wineloader"
      else
        bad "macrdna-wine uses the staged universal libvulkan.1.dylib for the $cx_arch_dir wineloader (rc=$rc)" "$out
$(cat "$STUB_CX_LOG")"
      fi
    done
  else
    skip "macrdna-wine per-architecture libvulkan.1.dylib selection (the x86_64 or arm64 test binaries did not compile)"
  fi
else
  skip "gaming installer fixture tests (zstd, shasum, cmake, lipo, install_name_tool, codesign and cc are required)"
fi

# --- 6b. gaming bottle.sh: CrossOver bottle enable/disable/status ---------------------------
# Throwaway CrossOver-style bottles and a throwaway SDK prefix; no CrossOver and no Wine.
BS="$RECIPES/gaming/bottle.sh"
BT="$TMP/bottle-test"
BP="$BT/prefix"
mkdir -p "$BP/share/vulkan/icd.d" "$BP/apps/gaming/lib" "$BT/stubbin"
for dll_dir in dxvk/x64 dxvk/x32 vkd3d-proton/x64 vkd3d-proton/x86; do mkdir -p "$BP/apps/gaming/dlls/$dll_dir"; done
: > "$BP/share/vulkan/icd.d/radeon_icd.json"
for dll in d3d8 d3d9 d3d10core d3d11 dxgi; do
  echo "dxvk-x64-$dll" > "$BP/apps/gaming/dlls/dxvk/x64/$dll.dll"
  echo "dxvk-x32-$dll" > "$BP/apps/gaming/dlls/dxvk/x32/$dll.dll"
done
for dll in d3d12 d3d12core; do
  echo "vkd3d-x64-$dll" > "$BP/apps/gaming/dlls/vkd3d-proton/x64/$dll.dll"
  echo "vkd3d-x86-$dll" > "$BP/apps/gaming/dlls/vkd3d-proton/x86/$dll.dll"
done

# A stub lsof that reports whatever LSOF_STUB_OUT holds, as `lsof -F pcn` would.
cat > "$BT/stubbin/lsof" <<'EOF'
#!/usr/bin/env bash
[[ -z "${LSOF_STUB_OUT:-}" ]] || cat "$LSOF_STUB_OUT"
exit 1
EOF
chmod +x "$BT/stubbin/lsof"

# Khronos loader fixtures: a real x86_64 dylib when the toolchain can build one.
have_loader_tools=0
if command -v cc >/dev/null 2>&1 && command -v lipo >/dev/null 2>&1 \
  && echo 'int mrd_stub(void){return 0;}' | cc -arch x86_64 -dynamiclib -x c - -o "$BP/apps/gaming/lib/libvulkan.1.dylib" 2>/dev/null; then
  have_loader_tools=1
  LOADER_WANT="$BP/apps/gaming/lib/libvulkan.1.dylib"
else
  : > "$BT/libvulkan.1.dylib"
  export CX_LIBVULKAN="$BT/libvulkan.1.dylib"
  LOADER_WANT="$CX_LIBVULKAN"
fi

# mk_bottle <dir> [full|bare]: a minimal CrossOver bottle. `full` carries the sections and
# values enable has to replace in place; `bare` carries neither managed section.
mk_bottle() {
  local b="$1" kind="${2:-full}"
  mkdir -p "$b/drive_c/windows/system32" "$b/drive_c/windows/syswow64"
  : > "$b/system.reg"
  echo "original-d3d11" > "$b/drive_c/windows/system32/d3d11.dll"
  if [[ "$kind" == full ]]; then
    echo "original-dxgi-wow" > "$b/drive_c/windows/syswow64/dxgi.dll"
    printf '%s\n' '[General]' '; keep this comment' '"Template" = "win10_64"' '' \
      '[EnvironmentVariables]' '"CX_GRAPHICS_BACKEND" = "d3dmetal"' '"MLG_WSI_MODE" = "windowed"' '"USER_KEY" = "keep me"' '' \
      '[Tail]' 'z=1' > "$b/cxbottle.conf"
    printf '%s\n' 'WINE REGISTRY Version 2' ';; All keys relative to \\User\\S-1-5-21' '' '#arch=win64' '' \
      '[Software\\Wine\\DllOverrides] 1700000000' '#time=1d9a3c0e1f2b3c4' '"d3d11"="builtin"' '"winemenubuilder.exe"=""' '' \
      '[Software\\Wine\\X11 Driver] 1700000001' '"Decorated"="Y"' '' > "$b/user.reg"
  else
    printf '%s\n' '[General]' '"Template" = "win10_64"' > "$b/cxbottle.conf"
    printf '%s\n' 'WINE REGISTRY Version 2' '' '[Software\\Wine\\X11 Driver] 1700000001' '"Decorated"="Y"' '' > "$b/user.reg"
  fi
}
TAB=$'\t'
same_tree() { diff -r "$1" "$2" >/dev/null 2>&1; }
count_in() { grep -cF -- "$2" "$1" 2>/dev/null || true; }

BOTTLES="$BT/Crossover Bottles"
EXTRA="$BT/Extra Bottles"
STEAM="$BOTTLES/Steam Test"
mkdir -p "$BOTTLES" "$EXTRA"
mk_bottle "$STEAM" full
mk_bottle "$EXTRA/Plain" bare
mkdir -p "$BOTTLES/NotABottle"
cp -Rp "$STEAM" "$BT/steam.orig"
cp -Rp "$EXTRA/Plain" "$BT/plain.orig"
export CX_BOTTLE_PATH=":$BOTTLES::$EXTRA:"
bottle() { "$BS" --prefix "$BP" "$@"; }

# list and status
out="$(bottle list 2>&1)"; rc=$?
if [[ $rc -eq 0 && "$out" == *"Steam Test"*disabled*"$STEAM"* && "$out" == *"Plain"*disabled* && "$out" != *NotABottle* ]]; then
  ok "bottle list finds the bottles across CX_BOTTLE_PATH, skipping empty segments and non-bottles"
else
  bad "bottle list finds the bottles across CX_BOTTLE_PATH, skipping empty segments and non-bottles (rc=$rc)" "$out"
fi
out="$(CX_BOTTLE_PATH="$BT/none" bottle list 2>&1)"; rc=$?
if [[ $rc -eq 0 && "$out" == *"no CrossOver bottles found"* ]]; then ok "bottle list reports an empty CX_BOTTLE_PATH"; else bad "bottle list reports an empty CX_BOTTLE_PATH (rc=$rc)" "$out"; fi
out="$(bottle status "Steam Test" 2>&1)"; rc=$?
if [[ $rc -eq 0 && "$out" == *"R9700:   disabled"* && "$out" == *"CX_GRAPHICS_BACKEND  d3dmetal"* && "$out" == *"MLG_WSI_MODE         windowed"* \
  && "$out" == *"CX_LIBVULKAN         <unset>"* && "$out" == *"0/7"* && "$out" == *"system32 0/5"* ]]; then
  ok "bottle status shows a disabled bottle's own settings"
else
  bad "bottle status shows a disabled bottle's own settings (rc=$rc)" "$out"
fi
out="$(bottle status 2>&1)"; rc=$?
if [[ $rc -eq 0 && "$out" == *"Bottle:  Steam Test"* && "$out" == *"Bottle:  Plain"* ]]; then ok "bottle status without a bottle covers every bottle"; else bad "bottle status without a bottle covers every bottle (rc=$rc)" "$out"; fi

# errors and bottle resolution
out="$(bottle enable Missing 2>&1)"; rc=$?
if [[ $rc -eq 1 && "$out" == *"no CrossOver bottle named 'Missing'"* && "$out" == *"$BOTTLES"* ]]; then ok "bottle enable names the searched directories for an unknown bottle"; else bad "bottle enable names the searched directories for an unknown bottle (rc=$rc)" "$out"; fi
out="$(bottle enable "$BOTTLES/NotABottle" 2>&1)"; rc=$?
if [[ $rc -eq 1 && "$out" == *"cxbottle.conf or system.reg is missing"* ]]; then ok "bottle enable rejects a directory without cxbottle.conf and system.reg"; else bad "bottle enable rejects a directory without cxbottle.conf and system.reg (rc=$rc)" "$out"; fi
out="$("$BS" --prefix "$EMPTY" enable "Steam Test" 2>&1)"; rc=$?
if [[ $rc -eq 1 && "$out" == *radeon_icd.json* ]]; then ok "bottle enable needs the RADV ICD in the prefix"; else bad "bottle enable needs the RADV ICD in the prefix (rc=$rc)" "$out"; fi
mkdir -p "$BT/icd-only/share/vulkan/icd.d"; : > "$BT/icd-only/share/vulkan/icd.d/radeon_icd.json"
out="$("$BS" --prefix "$BT/icd-only" enable "Steam Test" 2>&1)"; rc=$?
if [[ $rc -eq 1 && "$out" == *"app install gaming"* ]]; then ok "bottle enable points at 'macrdna app install gaming' when the DLLs are missing"; else bad "bottle enable points at 'macrdna app install gaming' when the DLLs are missing (rc=$rc)" "$out"; fi
if same_tree "$STEAM" "$BT/steam.orig"; then ok "failed bottle enable changes nothing"; else bad "failed bottle enable changes nothing"; fi
expect_exit "bottle.sh rejects an unknown command with exit 2" 2 "$BS" frobnicate
expect_exit "bottle.sh without a command exits with 2" 2 "$BS"
expect_exit "bottle enable without a bottle exits with 2" 2 "$BS" --prefix "$BP" enable
expect_exit "bottle enable rejects an unknown --mode with exit 2" 2 "$BS" --prefix "$BP" enable "Steam Test" --mode borderless
expect_exit "bottle list rejects --output with exit 2" 2 "$BS" --prefix "$BP" list --output auto
expect_exit "bottle status rejects an extra argument with exit 2" 2 "$BS" --prefix "$BP" status a b
out="$("$BS" --help 2>&1)"; rc=$?
if [[ $rc -eq 0 && "$out" == *Usage:* && "$out" == *--dry-run* && "$out" == *--force* && "$out" == *CX_BOTTLE_PATH* ]]; then ok "bottle.sh --help documents the commands and options"; else bad "bottle.sh --help documents the commands and options (rc=$rc)" "$out"; fi

# enable --dry-run prints the plan and modifies nothing
out="$(bottle enable "Steam Test" --output auto --mode fullscreen --hud fps --dry-run 2>&1)"; rc=$?
if [[ $rc -eq 0 && "$out" == *"Would enable"* && "$out" == *'"CX_GRAPHICS_BACKEND" = "wined3d"'* && "$out" == *"\"CX_LIBVULKAN\" = \"$LOADER_WANT\""* \
  && "$out" == *"\"VK_ICD_FILENAMES\" = \"$BP/share/vulkan/icd.d/radeon_icd.json\""* && "$out" == *'"MLG_WSI_OUTPUT" = "auto"'* \
  && "$out" == *'"d3d12core" = "native,builtin"'* && "$out" == *"replace d3d11.dll in system32"* && "$out" == *"add d3d12.dll to system32"* ]]; then
  ok "bottle enable --dry-run prints the planned changes"
else
  bad "bottle enable --dry-run prints the planned changes (rc=$rc)" "$out"
fi
if same_tree "$STEAM" "$BT/steam.orig"; then ok "bottle enable --dry-run modifies nothing"; else bad "bottle enable --dry-run modifies nothing"; fi

# enable
out="$(bottle enable "Steam Test" 2>&1)"; rc=$?
if [[ $rc -eq 0 ]]; then ok "bottle enable configures a bottle by name"; else bad "bottle enable configures a bottle by name (rc=$rc)" "$out"; fi
conf="$STEAM/cxbottle.conf"; reg="$STEAM/user.reg"; st="$STEAM/.macrdna-gaming.state"
ICD="$BP/share/vulkan/icd.d/radeon_icd.json"
conf_ok=1
for line in '"CX_GRAPHICS_BACKEND" = "wined3d"' "\"CX_LIBVULKAN\" = \"$LOADER_WANT\"" "\"VK_ICD_FILENAMES\" = \"$ICD\"" \
  "\"VK_DRIVER_FILES\" = \"$ICD\"" '"MACRDNA_SOCKET" = "/tmp/macrdnad.sock"' '; keep this comment' '"USER_KEY" = "keep me"' '[Tail]' 'z=1'; do
  grep -qxF -- "$line" "$conf" || { conf_ok=0; bad "cxbottle.conf holds: $line" "$(cat "$conf")"; }
done
if (( conf_ok )); then ok "bottle enable writes the managed keys and keeps every other line of cxbottle.conf"; fi
if [[ "$(count_in "$conf" '"CX_GRAPHICS_BACKEND"')" == 1 && "$(count_in "$conf" '[EnvironmentVariables]')" == 1 ]]; then ok "bottle enable replaces CX_GRAPHICS_BACKEND in place instead of adding a second one"; else bad "bottle enable replaces CX_GRAPHICS_BACKEND in place instead of adding a second one" "$(cat "$conf")"; fi
if ! grep -q 'MLG_WSI_MODE\|MLG_WSI_OUTPUT\|DXVK_HUD' "$conf"; then ok "bottle enable without --output/--mode/--hud clears those optional keys"; else bad "bottle enable without --output/--mode/--hud clears those optional keys" "$(cat "$conf")"; fi
reg_ok=1
for name in d3d8 d3d9 d3d10core d3d11 d3d12 d3d12core dxgi; do
  [[ "$(count_in "$reg" "\"$name\"=\"native,builtin\"")" == 1 ]] || reg_ok=0
done
if (( reg_ok )) && grep -qxF '"winemenubuilder.exe"=""' "$reg" && grep -qxF '[Software\\Wine\\X11 Driver] 1700000001' "$reg" \
  && grep -qxF '[Software\\Wine\\DllOverrides] 1700000000' "$reg" && grep -qxF '#time=1d9a3c0e1f2b3c4' "$reg" && [[ "$(count_in "$reg" '"d3d11"=')" == 1 ]]; then
  ok "bottle enable sets the seven DllOverrides to native,builtin and keeps the rest of user.reg"
else
  bad "bottle enable sets the seven DllOverrides to native,builtin and keeps the rest of user.reg" "$(cat "$reg")"
fi
dll_ok=1
for dll in d3d8 d3d9 d3d10core d3d11 dxgi; do
  cmp -s "$BP/apps/gaming/dlls/dxvk/x64/$dll.dll" "$STEAM/drive_c/windows/system32/$dll.dll" || dll_ok=0
  cmp -s "$BP/apps/gaming/dlls/dxvk/x32/$dll.dll" "$STEAM/drive_c/windows/syswow64/$dll.dll" || dll_ok=0
done
for dll in d3d12 d3d12core; do
  cmp -s "$BP/apps/gaming/dlls/vkd3d-proton/x64/$dll.dll" "$STEAM/drive_c/windows/system32/$dll.dll" || dll_ok=0
  cmp -s "$BP/apps/gaming/dlls/vkd3d-proton/x86/$dll.dll" "$STEAM/drive_c/windows/syswow64/$dll.dll" || dll_ok=0
done
if (( dll_ok )); then ok "bottle enable stages DXVK and vkd3d-proton into system32 and syswow64"; else bad "bottle enable stages DXVK and vkd3d-proton into system32 and syswow64"; fi
if [[ "$(cat "$STEAM/.macrdna-gaming.backup/system32/d3d11.dll" 2>/dev/null)" == original-d3d11 && "$(cat "$STEAM/.macrdna-gaming.backup/syswow64/dxgi.dll" 2>/dev/null)" == original-dxgi-wow \
  && ! -e "$STEAM/.macrdna-gaming.backup/system32/d3d12.dll" ]]; then
  ok "bottle enable backs up only the DLLs that existed"
else
  bad "bottle enable backs up only the DLLs that existed" "$(find "$STEAM/.macrdna-gaming.backup" 2>&1)"
fi
if grep -qxF "dll${TAB}system32${TAB}d3d11.dll${TAB}pre" "$st" && grep -qxF "dll${TAB}system32${TAB}d3d12.dll${TAB}new" "$st" \
  && grep -qxF "conf${TAB}CX_GRAPHICS_BACKEND${TAB}0${TAB}\"CX_GRAPHICS_BACKEND\" = \"d3dmetal\"" "$st" && grep -qxF "conf${TAB}CX_LIBVULKAN${TAB}<absent>" "$st" \
  && grep -qxF "reg${TAB}d3d11${TAB}1${TAB}\"d3d11\"=\"builtin\"" "$st" && grep -qxF "reg${TAB}dxgi${TAB}<absent>" "$st"; then
  ok "bottle enable records the original values and the pre-existing/new DLL manifest in .macrdna-gaming.state"
else
  bad "bottle enable records the original values and the pre-existing/new DLL manifest in .macrdna-gaming.state" "$(cat "$st" 2>&1)"
fi
if [[ -z "$(find "$STEAM" -name '*.tmp*' -o -name '*.macrdna-tmp' 2>/dev/null)" ]]; then ok "bottle enable leaves no temporary files behind"; else bad "bottle enable leaves no temporary files behind" "$(find "$STEAM" -name '*.tmp*' -o -name '*.macrdna-tmp')"; fi
out="$(bottle status "Steam Test" 2>&1)"
if [[ "$out" == *"R9700:   enabled"* && "$out" == *"CX_GRAPHICS_BACKEND  wined3d"* && "$out" == *"7/7 native,builtin"* && "$out" == *"system32 5/5, syswow64 5/5"* && "$out" == *"system32 2/2, syswow64 2/2"* ]]; then
  ok "bottle status shows an enabled bottle"
else
  bad "bottle status shows an enabled bottle" "$out"
fi
out="$(bottle list 2>&1)"
if [[ "$out" == *"Steam Test"*enabled* ]]; then ok "bottle list marks an enabled bottle"; else bad "bottle list marks an enabled bottle" "$out"; fi

# re-enable with direct scanout settings, then without: optional keys follow the flags, originals stay
cp "$st" "$BT/steam.state.first"
out="$(bottle enable "Steam Test" --output auto --mode fullscreen --hud fps --socket "$BT/mrd daemon.sock" 2>&1)"; rc=$?
if [[ $rc -eq 0 && "$(grep -cxF '"MLG_WSI_OUTPUT" = "auto"' "$conf")" == 1 && "$(grep -cxF '"MLG_WSI_MODE" = "fullscreen"' "$conf")" == 1 \
  && "$(grep -cxF '"DXVK_HUD" = "fps"' "$conf")" == 1 && "$(grep -cxF "\"MACRDNA_SOCKET\" = \"$BT/mrd daemon.sock\"" "$conf")" == 1 ]]; then
  ok "bottle enable --output/--mode/--hud/--socket sets the optional keys"
else
  bad "bottle enable --output/--mode/--hud/--socket sets the optional keys (rc=$rc)" "$out
$(cat "$conf")"
fi
if cmp -s "$st" "$BT/steam.state.first" && [[ "$(cat "$STEAM/.macrdna-gaming.backup/system32/d3d11.dll")" == original-d3d11 ]]; then
  ok "re-enabling keeps the first-enable state and backups"
else
  bad "re-enabling keeps the first-enable state and backups" "$(cat "$st")"
fi
out="$(bottle enable "Steam Test" 2>&1)"; rc=$?
if [[ $rc -eq 0 ]] && ! grep -q 'MLG_WSI_OUTPUT\|MLG_WSI_MODE\|DXVK_HUD' "$conf" && grep -qxF '"MACRDNA_SOCKET" = "/tmp/macrdnad.sock"' "$conf" \
  && [[ "$(count_in "$conf" '"CX_LIBVULKAN"')" == 1 && "$(count_in "$reg" '"d3d11"=')" == 1 ]]; then
  ok "re-enabling without --output/--mode/--hud returns to windowed Metal WSI without duplicating keys"
else
  bad "re-enabling without --output/--mode/--hud returns to windowed Metal WSI without duplicating keys (rc=$rc)" "$out
$(cat "$conf")"
fi
if cmp -s "$st" "$BT/steam.state.first" && [[ "$(cat "$STEAM/.macrdna-gaming.backup/system32/d3d11.dll")" == original-d3d11 ]]; then
  ok "repeated re-enabling never overwrites the original backup or state"
else
  bad "repeated re-enabling never overwrites the original backup or state"
fi

# disable restores the bottle exactly
out="$(bottle disable "Steam Test" --dry-run 2>&1)"; rc=$?
if [[ $rc -eq 0 && "$out" == *"Would disable"* && "$out" == *"restore d3d11.dll in system32"* && "$out" == *"remove d3d12.dll from system32"* && -f "$st" ]]; then ok "bottle disable --dry-run prints the plan and keeps the state"; else bad "bottle disable --dry-run prints the plan and keeps the state (rc=$rc)" "$out"; fi
out="$(bottle disable "Steam Test" 2>&1)"; rc=$?
if [[ $rc -eq 0 ]] && same_tree "$STEAM" "$BT/steam.orig"; then
  ok "bottle disable restores the bottle exactly (conf, user.reg, DLLs) and removes the state and backups"
else
  bad "bottle disable restores the bottle exactly (conf, user.reg, DLLs) and removes the state and backups (rc=$rc)" "$out
$(diff -r "$BT/steam.orig" "$STEAM" 2>&1)"
fi
if [[ ! -e "$st" && ! -e "$STEAM/.macrdna-gaming.backup" ]] && grep -qxF '"CX_GRAPHICS_BACKEND" = "d3dmetal"' "$conf" && grep -qxF '"MLG_WSI_MODE" = "windowed"' "$conf" && grep -qxF '"d3d11"="builtin"' "$reg" \
  && [[ "$(cat "$STEAM/drive_c/windows/system32/d3d11.dll")" == original-d3d11 && ! -e "$STEAM/drive_c/windows/system32/d3d12.dll" ]]; then
  ok "bottle disable brings back CX_GRAPHICS_BACKEND=d3dmetal, the old override and the original DLLs"
else
  bad "bottle disable brings back CX_GRAPHICS_BACKEND=d3dmetal, the old override and the original DLLs"
fi
out="$(bottle disable "Steam Test" 2>&1)"; rc=$?
if [[ $rc -eq 1 && "$out" == *"not enabled"* ]]; then ok "bottle disable fails cleanly on a bottle that is not enabled"; else bad "bottle disable fails cleanly on a bottle that is not enabled (rc=$rc)" "$out"; fi

# a bottle without the managed sections: they are created, then removed again
PLAIN="$EXTRA/Plain"
out="$(bottle enable Plain --output DP-1 --mode fullscreen 2>&1)"; rc=$?
if [[ $rc -eq 0 && "$(grep -cxF '[EnvironmentVariables]' "$PLAIN/cxbottle.conf")" == 1 && "$(grep -cxF '"MLG_WSI_OUTPUT" = "DP-1"' "$PLAIN/cxbottle.conf")" == 1 \
  && "$(grep -c '^\[Software\\\\Wine\\\\DllOverrides\] [0-9]*$' "$PLAIN/user.reg")" == 1 && "$(grep -c 'native,builtin' "$PLAIN/user.reg")" == 7 \
  && ! -e "$PLAIN/drive_c/windows/system32/d3d11.dll.macrdna-tmp" ]]; then
  ok "bottle enable creates [EnvironmentVariables] and [Software\\\\Wine\\\\DllOverrides] when they are absent"
else
  bad "bottle enable creates [EnvironmentVariables] and [Software\\\\Wine\\\\DllOverrides] when they are absent (rc=$rc)" "$out
$(cat "$PLAIN/cxbottle.conf" "$PLAIN/user.reg")"
fi
out="$(bottle disable Plain 2>&1)"; rc=$?
if [[ $rc -eq 0 ]] && same_tree "$PLAIN" "$BT/plain.orig"; then ok "bottle disable removes the sections it created and restores the bottle exactly"; else bad "bottle disable removes the sections it created and restores the bottle exactly (rc=$rc)" "$out
$(diff -r "$BT/plain.orig" "$PLAIN" 2>&1)"; fi

# a running wineserver blocks enable and disable unless --force
BOTTLE_PHYS="$(cd "$PLAIN" && pwd -P)"
printf 'p4242\ncwineserver\nn%s/system.reg\n' "$BOTTLE_PHYS" > "$BT/lsof.holds"
printf 'p4243\ncwineserver\nn%s\n' "$BOTTLE_PHYS" > "$BT/lsof.cwd"
printf 'p4244\ncFinder\nn%s/system.reg\n' "$BOTTLE_PHYS" > "$BT/lsof.other"
printf 'p4245\ncwineserver\nn%s\n' "$BT/some-other-bottle" > "$BT/lsof.elsewhere"
for holder in holds cwd; do
  out="$(PATH="$BT/stubbin:$PATH" LSOF_STUB_OUT="$BT/lsof.$holder" bottle enable Plain 2>&1)"; rc=$?
  if [[ $rc -eq 1 && "$out" == *wineserver* && "$out" == *"--force"* ]] && same_tree "$PLAIN" "$BT/plain.orig"; then
    ok "bottle enable refuses while a wineserver holds the bottle ($holder)"
  else
    bad "bottle enable refuses while a wineserver holds the bottle ($holder) (rc=$rc)" "$out"
  fi
done
out="$(PATH="$BT/stubbin:$PATH" LSOF_STUB_OUT="$BT/lsof.holds" bottle enable Plain --dry-run 2>&1)"; rc=$?
if [[ $rc -eq 0 && "$out" == *"Would enable"* && "$out" == *"4242"* ]]; then ok "bottle enable --dry-run warns about a running wineserver"; else bad "bottle enable --dry-run warns about a running wineserver (rc=$rc)" "$out"; fi
for holder in other elsewhere; do
  out="$(PATH="$BT/stubbin:$PATH" LSOF_STUB_OUT="$BT/lsof.$holder" bottle enable Plain 2>&1)"; rc=$?
  if [[ $rc -eq 0 ]]; then ok "bottle enable ignores a holder that is not this bottle's wineserver ($holder)"; else bad "bottle enable ignores a holder that is not this bottle's wineserver ($holder) (rc=$rc)" "$out"; fi
  bottle disable Plain >/dev/null 2>&1
done
out="$(PATH="$BT/stubbin:$PATH" LSOF_STUB_OUT="$BT/lsof.holds" bottle enable Plain --force 2>&1)"; rc=$?
if [[ $rc -eq 0 && "$out" == *"--force"* && -f "$PLAIN/.macrdna-gaming.state" ]]; then ok "bottle enable --force proceeds past a running wineserver"; else bad "bottle enable --force proceeds past a running wineserver (rc=$rc)" "$out"; fi
out="$(PATH="$BT/stubbin:$PATH" LSOF_STUB_OUT="$BT/lsof.holds" bottle disable Plain 2>&1)"; rc=$?
if [[ $rc -eq 1 && "$out" == *wineserver* && -f "$PLAIN/.macrdna-gaming.state" ]]; then ok "bottle disable refuses while a wineserver holds the bottle"; else bad "bottle disable refuses while a wineserver holds the bottle (rc=$rc)" "$out"; fi
out="$(PATH="$BT/stubbin:$PATH" LSOF_STUB_OUT="$BT/lsof.holds" bottle disable Plain --force 2>&1)"; rc=$?
if [[ $rc -eq 0 ]] && same_tree "$PLAIN" "$BT/plain.orig"; then ok "bottle disable --force restores the bottle past a running wineserver"; else bad "bottle disable --force restores the bottle past a running wineserver (rc=$rc)" "$out"; fi

# paths: absolute, relative, and the stock bash
out="$(bottle enable "$STEAM" 2>&1)"; rc=$?
if [[ $rc -eq 0 && -f "$st" ]]; then ok "bottle enable accepts an absolute bottle path with spaces"; else bad "bottle enable accepts an absolute bottle path with spaces (rc=$rc)" "$out"; fi
out="$(in_dir "$BOTTLES" bottle disable "./Steam Test" 2>&1)"; rc=$?
if [[ $rc -eq 0 ]] && same_tree "$STEAM" "$BT/steam.orig"; then ok "bottle disable accepts a relative bottle path"; else bad "bottle disable accepts a relative bottle path (rc=$rc)" "$out"; fi
out="$(/bin/bash "$BS" --prefix "$BP" enable "Steam Test" --output auto --hud fps 2>&1)"; rc=$?
out2="$(/bin/bash "$BS" --prefix "$BP" status "Steam Test" 2>&1)"
if [[ $rc -eq 0 && "$out2" == *"MLG_WSI_OUTPUT       auto"* && "$out2" == *"DXVK_HUD             fps"* ]]; then ok "bottle.sh enable and status work under /bin/bash"; else bad "bottle.sh enable and status work under /bin/bash (rc=$rc)" "$out
$out2"; fi
out="$(/bin/bash "$BS" --prefix "$BP" disable "Steam Test" 2>&1)"; rc=$?
if [[ $rc -eq 0 ]] && same_tree "$STEAM" "$BT/steam.orig"; then ok "bottle.sh disable restores the bottle under /bin/bash"; else bad "bottle.sh disable restores the bottle under /bin/bash (rc=$rc)" "$out"; fi

# an explicit CX_LIBVULKAN wins and is not arch-checked; the loader search needs an x86_64 slice
printf 'fake' > "$BT/own-libvulkan.dylib"
out="$(CX_LIBVULKAN="$BT/own-libvulkan.dylib" bottle enable "Steam Test" 2>&1)"; rc=$?
if [[ $rc -eq 0 ]] && grep -qxF "\"CX_LIBVULKAN\" = \"$BT/own-libvulkan.dylib\"" "$STEAM/cxbottle.conf"; then ok "bottle enable honours an explicit CX_LIBVULKAN"; else bad "bottle enable honours an explicit CX_LIBVULKAN (rc=$rc)" "$out"; fi
bottle disable "Steam Test" >/dev/null 2>&1
if (( have_loader_tools )); then
  BP2="$BT/prefix2"
  cp -R "$BP" "$BP2"
  echo 'int mrd_stub(void){return 0;}' | cc -arch arm64 -dynamiclib -x c - -o "$BP2/apps/gaming/lib/libvulkan.1.dylib" 2>/dev/null
  mkdir -p "$BP2/lib"
  echo 'int mrd_stub(void){return 0;}' | cc -arch x86_64 -dynamiclib -x c - -o "$BP2/lib/libvulkan.1.dylib" 2>/dev/null
  out="$("$BS" --prefix "$BP2" enable "Steam Test" 2>&1)"; rc=$?
  if [[ $rc -eq 0 ]] && grep -qxF "\"CX_LIBVULKAN\" = \"$BP2/lib/libvulkan.1.dylib\"" "$STEAM/cxbottle.conf"; then
    ok "bottle enable skips an arm64-only libvulkan.1.dylib and picks the x86_64 one"
  else
    bad "bottle enable skips an arm64-only libvulkan.1.dylib and picks the x86_64 one (rc=$rc)" "$out"
  fi
  "$BS" --prefix "$BP2" disable "Steam Test" >/dev/null 2>&1
  rm -f "$BP2/lib/libvulkan.1.dylib"
  # The no-loader case only runs where no x86_64 system loader exists; an arm64-only
  # Homebrew libvulkan.1.dylib (Apple Silicon) is skipped by bottle.sh and does not count.
  system_x86_loader=0
  for sys_loader in /usr/local/lib/libvulkan.1.dylib /opt/homebrew/lib/libvulkan.1.dylib; do
    [[ -f "$sys_loader" ]] || continue
    case " $(lipo -archs "$sys_loader" 2>/dev/null) " in *" x86_64 "*) system_x86_loader=1 ;; esac
  done
  if (( ! system_x86_loader )); then
    out="$(VULKAN_SDK='' "$BS" --prefix "$BP2" enable "Steam Test" 2>&1)"; rc=$?
    if [[ $rc -eq 1 && "$out" == *"no x86_64 Khronos libvulkan.1.dylib"* && "$out" == *"app install gaming"* ]] && same_tree "$STEAM" "$BT/steam.orig"; then
      ok "bottle enable fails with guidance when no x86_64 Vulkan loader exists"
    else
      bad "bottle enable fails with guidance when no x86_64 Vulkan loader exists (rc=$rc)" "$out"
    fi
  else
    skip "bottle enable without any x86_64 Vulkan loader (a system x86_64 libvulkan.1.dylib is installed)"
  fi
else
  skip "bottle enable x86_64 loader selection (cc and lipo are required)"
fi

# DLL symlinks, symlinked bottle files and directories, config syntax and line endings,
# values CrossOver would rewrite, a missing user.reg, and an interrupted first enable
SC="$BT/Scratch"
mkdir -p "$SC"

# (a) live and dangling DLL symlinks are backed up and restored as the links they were
LINKS="$SC/Links"
mk_bottle "$LINKS" bare
echo outside-target > "$SC/outside.dll"
rm -f "$LINKS/drive_c/windows/system32/d3d11.dll"
ln -s "$SC/outside.dll" "$LINKS/drive_c/windows/system32/d3d11.dll"
ln -s "$SC/missing-target.dll" "$LINKS/drive_c/windows/system32/dxgi.dll"
ln -s ../system32/d3d11.dll "$LINKS/drive_c/windows/syswow64/d3d9.dll"
out="$(bottle enable "$LINKS" 2>&1)"; rc=$?
LK32="$LINKS/drive_c/windows/system32"; LKB="$LINKS/.macrdna-gaming.backup"
if [[ $rc -eq 0 && ! -L "$LK32/d3d11.dll" && ! -L "$LK32/dxgi.dll" && ! -L "$LINKS/drive_c/windows/syswow64/d3d9.dll" \
  && "$(cat "$SC/outside.dll")" == outside-target && ! -e "$SC/missing-target.dll" ]] \
  && cmp -s "$BP/apps/gaming/dlls/dxvk/x64/d3d11.dll" "$LK32/d3d11.dll" && cmp -s "$BP/apps/gaming/dlls/dxvk/x64/dxgi.dll" "$LK32/dxgi.dll"; then
  ok "bottle enable replaces DLL symlinks with real files and never writes through them"
else
  bad "bottle enable replaces DLL symlinks with real files and never writes through them (rc=$rc)" "$out"
fi
if [[ -L "$LKB/system32/d3d11.dll" && -L "$LKB/system32/dxgi.dll" && -L "$LKB/syswow64/d3d9.dll" \
  && "$(readlink "$LKB/system32/d3d11.dll")" == "$SC/outside.dll" && "$(readlink "$LKB/system32/dxgi.dll")" == "$SC/missing-target.dll" \
  && "$(readlink "$LKB/syswow64/d3d9.dll")" == ../system32/d3d11.dll ]]; then
  ok "bottle enable backs up live and dangling DLL symlinks as symlinks"
else
  bad "bottle enable backs up live and dangling DLL symlinks as symlinks" "$(ls -l "$LKB/system32" "$LKB/syswow64" 2>&1)"
fi
out="$(bottle disable "$LINKS" 2>&1)"; rc=$?
if [[ $rc -eq 0 && -L "$LK32/d3d11.dll" && -L "$LK32/dxgi.dll" && -L "$LINKS/drive_c/windows/syswow64/d3d9.dll" \
  && "$(readlink "$LK32/d3d11.dll")" == "$SC/outside.dll" && "$(readlink "$LK32/dxgi.dll")" == "$SC/missing-target.dll" \
  && "$(readlink "$LINKS/drive_c/windows/syswow64/d3d9.dll")" == ../system32/d3d11.dll \
  && "$(cat "$SC/outside.dll")" == outside-target && ! -e "$SC/missing-target.dll" && ! -e "$LKB" \
  && -z "$(find "$LINKS" -name '*.macrdna-tmp' -o -name '*.tmp.*')" ]]; then
  ok "bottle disable restores live and dangling DLL symlinks verbatim without dereferencing them"
else
  bad "bottle disable restores live and dangling DLL symlinks verbatim without dereferencing them (rc=$rc)" "$out
$(ls -l "$LK32" 2>&1)"
fi

# (b) symlinked config files and directories that leave the bottle are refused; links inside are fine
mk_bottle "$SC/LinkConf" bare
mv "$SC/LinkConf/cxbottle.conf" "$SC/outside.conf"
ln -s "$SC/outside.conf" "$SC/LinkConf/cxbottle.conf"
cp -p "$SC/outside.conf" "$SC/outside.conf.orig"
out="$(bottle enable "$SC/LinkConf" 2>&1)"; rc=$?
if [[ $rc -eq 1 && "$out" == *"cxbottle.conf is a symbolic link"* && -L "$SC/LinkConf/cxbottle.conf" && ! -e "$SC/LinkConf/.macrdna-gaming.state" ]] \
  && cmp -s "$SC/outside.conf" "$SC/outside.conf.orig"; then
  ok "bottle enable refuses a symlinked cxbottle.conf and leaves its target alone"
else
  bad "bottle enable refuses a symlinked cxbottle.conf and leaves its target alone (rc=$rc)" "$out"
fi
mk_bottle "$SC/LinkReg" bare
ln -s "$SC/missing.reg" "$SC/LinkReg/user.reg.new" && mv -f "$SC/LinkReg/user.reg.new" "$SC/LinkReg/user.reg"
out="$(bottle enable "$SC/LinkReg" 2>&1)"; rc=$?
if [[ $rc -eq 1 && "$out" == *"user.reg is a symbolic link"* && ! -e "$SC/missing.reg" && ! -e "$SC/LinkReg/.macrdna-gaming.state" ]]; then
  ok "bottle enable refuses a dangling user.reg symlink"
else
  bad "bottle enable refuses a dangling user.reg symlink (rc=$rc)" "$out"
fi
for linked in system32 syswow64; do
  mk_bottle "$SC/Link32-$linked" bare
  mv "$SC/Link32-$linked/drive_c/windows/$linked" "$SC/outside-$linked"
  ln -s "$SC/outside-$linked" "$SC/Link32-$linked/drive_c/windows/$linked"
  cp -Rp "$SC/outside-$linked" "$SC/outside-$linked.orig"
  out="$(bottle enable "$SC/Link32-$linked" 2>&1)"; rc=$?
  if [[ $rc -eq 1 && "$out" == *"outside the bottle"* && ! -e "$SC/Link32-$linked/.macrdna-gaming.state" ]] && same_tree "$SC/outside-$linked" "$SC/outside-$linked.orig"; then
    ok "bottle enable refuses a $linked directory that resolves outside the bottle"
  else
    bad "bottle enable refuses a $linked directory that resolves outside the bottle (rc=$rc)" "$out"
  fi
done
mk_bottle "$SC/LinkDrive" bare
mv "$SC/LinkDrive/drive_c" "$SC/outside-drive_c"
ln -s "$SC/outside-drive_c" "$SC/LinkDrive/drive_c"
out="$(bottle enable "$SC/LinkDrive" 2>&1)"; rc=$?
if [[ $rc -eq 1 && "$out" == *"outside the bottle"* ]]; then ok "bottle enable refuses a drive_c that resolves outside the bottle"; else bad "bottle enable refuses a drive_c that resolves outside the bottle (rc=$rc)" "$out"; fi
mk_bottle "$SC/LinkInside" bare
mv "$SC/LinkInside/drive_c/windows/system32" "$SC/LinkInside/drive_c/windows/sys32real"
ln -s sys32real "$SC/LinkInside/drive_c/windows/system32"
out="$(bottle enable "$SC/LinkInside" 2>&1)"; rc=$?
out2="$(bottle disable "$SC/LinkInside" 2>&1)"; rc2=$?
if [[ $rc -eq 0 && $rc2 -eq 0 && -L "$SC/LinkInside/drive_c/windows/system32" && "$(cat "$SC/LinkInside/drive_c/windows/sys32real/d3d11.dll")" == original-d3d11 \
  && ! -e "$SC/LinkInside/drive_c/windows/sys32real/d3d12.dll" ]]; then
  ok "bottle enable and disable accept a system32 link that stays inside the bottle"
else
  bad "bottle enable and disable accept a system32 link that stays inside the bottle (rc=$rc/$rc2)" "$out
$out2"
fi

# (c) CrossOver config syntax: any-case section, unquoted keys, inline comments, CRLF
CRLF="$SC/Crlf"
mk_bottle "$CRLF" bare
printf '%s\r\n' '[General]' '"Template" = "win10_64"' '' '[environmentvariables] ; env' \
  'cx_graphics_backend = d3dmetal ; the original' '"mlg_wsi_mode" = "windowed" ; with "quotes" in it' '"USER_KEY" = "keep me"' \
  '; "DXVK_HUD" = "commented out"' > "$CRLF/cxbottle.conf"
printf '%s\r\n' 'WINE REGISTRY Version 2' '' '[Software\\Wine\\DllOverrides] 1700000000' '#time=1d9a3c0e1f2b3c4' \
  '"d3d11" = "builtin"' '' > "$CRLF/user.reg"
cp -Rp "$CRLF" "$SC/Crlf.orig"
out="$(bottle status "$CRLF" 2>&1)"
if [[ "$out" == *"CX_GRAPHICS_BACKEND  d3dmetal"$'\n'* && "$out" == *"MLG_WSI_MODE         windowed"$'\n'* && "$out" != *"the original"* && "$out" != *quotes* ]]; then
  ok "bottle status reads unquoted keys and quoted values without their inline comments"
else
  bad "bottle status reads unquoted keys and quoted values without their inline comments" "$out"
fi
out="$(bottle enable "$CRLF" --mode fullscreen --hud fps 2>&1)"; rc=$?
cc="$CRLF/cxbottle.conf"; cr="$CRLF/user.reg"
if [[ $rc -eq 0 && "$(grep -ci '^\[environmentvariables\]' "$cc")" == 1 && "$(grep -ci 'CX_GRAPHICS_BACKEND' "$cc")" == 1 \
  && "$(grep -ci 'MLG_WSI_MODE' "$cc")" == 1 && "$(grep -cxF $'"CX_GRAPHICS_BACKEND" = "wined3d"\r' "$cc")" == 1 \
  && "$(grep -cxF $'"MLG_WSI_MODE" = "fullscreen"\r' "$cc")" == 1 && "$(grep -cxF $'"DXVK_HUD" = "fps"\r' "$cc")" == 1 \
  && "$(grep -cxF $'; "DXVK_HUD" = "commented out"\r' "$cc")" == 1 && "$(grep -cF 'the original' "$cc")" == 0 ]]; then
  ok "bottle enable edits an any-case [environmentvariables] section and unquoted keys in place"
else
  bad "bottle enable edits an any-case [environmentvariables] section and unquoted keys in place (rc=$rc)" "$out
$(cat -A "$cc")"
fi
if [[ "$(grep -vc $'\r$' "$cc")" == 0 && "$(grep -vc $'\r$' "$cr")" == 0 && "$(grep -c $'\r$' "$cr")" -ge 10 \
  && "$(grep -c '"d3d11"' "$cr")" == 1 && "$(grep -cF '"d3d11"="native,builtin"' "$cr")" == 1 ]]; then
  ok "bottle enable keeps CRLF line endings in cxbottle.conf and user.reg"
else
  bad "bottle enable keeps CRLF line endings in cxbottle.conf and user.reg" "$(cat -A "$cc" "$cr")"
fi
out="$(bottle status "$CRLF" 2>&1)"
if [[ "$out" == *"R9700:   enabled"* && "$out" == *"CX_GRAPHICS_BACKEND  wined3d"$'\n'* && "$out" == *"DXVK_HUD             fps"$'\n'* && "$out" == *"7/7 native,builtin"* ]]; then
  ok "bottle status reads a CRLF bottle after enable"
else
  bad "bottle status reads a CRLF bottle after enable" "$out"
fi
out="$(bottle disable "$CRLF" 2>&1)"; rc=$?
if [[ $rc -eq 0 ]] && same_tree "$CRLF" "$SC/Crlf.orig"; then
  ok "bottle disable restores a CRLF bottle byte for byte"
else
  bad "bottle disable restores a CRLF bottle byte for byte (rc=$rc)" "$out
$(diff -r "$SC/Crlf.orig" "$CRLF" 2>&1)"
fi

# a file without a final newline stays that way
NOEOL="$SC/NoEol"
mk_bottle "$NOEOL" bare
printf '%s\n%s' '[General]' '"Template" = "win10_64"' > "$NOEOL/cxbottle.conf"
cp -Rp "$NOEOL" "$SC/NoEol.orig"
bottle enable "$NOEOL" >/dev/null 2>&1; rc=$?
if [[ $rc -eq 0 && "$(tail -c 1 "$NOEOL/cxbottle.conf" | od -An -c | tr -d ' ')" != '\n' ]] && bottle disable "$NOEOL" >/dev/null 2>&1 && same_tree "$NOEOL" "$SC/NoEol.orig"; then
  ok "bottle enable and disable keep a cxbottle.conf without a final newline as it was"
else
  bad "bottle enable and disable keep a cxbottle.conf without a final newline as it was (rc=$rc)" "$(diff -r "$SC/NoEol.orig" "$NOEOL" 2>&1)"
fi

# (d) values CrossOver would expand or misread are refused before anything changes
for bad_flag in "--hud:\${HOME}" "--hud:a\${B}c" "--socket:/tmp/\${USER}.sock" "--socket:~/mrd.sock" "--output:DP-1:~x" "--hud:say\"hi" "--hud:back\\slash"; do
  out="$(bottle enable "Steam Test" "${bad_flag%%:*}" "${bad_flag#*:}" 2>&1)"; rc=$?
  if [[ $rc -eq 1 && "$out" == *"refusing a value"* ]] && same_tree "$STEAM" "$BT/steam.orig"; then
    ok "bottle enable refuses ${bad_flag%%:*} ${bad_flag#*:}"
  else
    bad "bottle enable refuses ${bad_flag%%:*} ${bad_flag#*:} (rc=$rc)" "$out"
  fi
done
out="$(CX_LIBVULKAN="$BT/\${HOME}/libvulkan.1.dylib" bottle enable "Steam Test" 2>&1)"; rc=$?
if [[ $rc -eq 1 && "$out" == *"refusing a value"* ]] && same_tree "$STEAM" "$BT/steam.orig"; then ok "bottle enable refuses a \${VAR} in CX_LIBVULKAN"; else bad "bottle enable refuses a \${VAR} in CX_LIBVULKAN (rc=$rc)" "$out"; fi

# (e) a missing or empty user.reg is created with a Wine header and removed again by disable
for reg_case in missing empty; do
  NOREG="$SC/NoReg-$reg_case"
  mk_bottle "$NOREG" bare
  if [[ "$reg_case" == missing ]]; then rm -f "$NOREG/user.reg"; else : > "$NOREG/user.reg"; fi
  out="$(bottle enable "$NOREG" 2>&1)"; rc=$?
  nr="$NOREG/user.reg"
  if [[ $rc -eq 0 && "$(sed -n 1p "$nr")" == 'WINE REGISTRY Version 2' && "$(sed -n 2p "$nr")" == ';; All keys relative to \\User\\S-1-5-21-0-0-0-1000' \
    && "$(grep -c '^\[Software\\\\Wine\\\\DllOverrides\] [0-9]*$' "$nr")" == 1 && "$(grep -c 'native,builtin' "$nr")" == 7 \
    && -f "$NOREG/.macrdna-gaming.state" ]] && grep -qxF "meta${TAB}user_reg_created${TAB}1" "$NOREG/.macrdna-gaming.state"; then
    ok "bottle enable creates a $reg_case user.reg with the Wine registry header and records it"
  else
    bad "bottle enable creates a $reg_case user.reg with the Wine registry header and records it (rc=$rc)" "$out
$(cat "$nr" 2>&1)"
  fi
  out="$(bottle status "$NOREG" 2>&1)"
  if [[ "$out" == *"7/7 native,builtin"* ]]; then ok "bottle status reads the created user.reg ($reg_case)"; else bad "bottle status reads the created user.reg ($reg_case)" "$out"; fi
  out="$(bottle disable "$NOREG" 2>&1)"; rc=$?
  if [[ $rc -eq 0 && ! -s "$NOREG/user.reg" ]] && { [[ "$reg_case" == empty ]] || [[ ! -e "$NOREG/user.reg" ]]; }; then
    ok "bottle disable removes the user.reg that enable created ($reg_case)"
  else
    bad "bottle disable removes the user.reg that enable created ($reg_case) (rc=$rc)" "$out
$(ls -l "$NOREG" 2>&1)"
  fi
done

# an interrupted first enable (a DLL that cannot be backed up) leaves nothing behind
if [[ "$(id -u)" != 0 ]]; then
  FAIL="$SC/Fail"
  mk_bottle "$FAIL" bare
  cp -Rp "$FAIL" "$SC/Fail.orig"
  chmod 000 "$FAIL/drive_c/windows/system32/d3d11.dll"
  out="$(bottle enable "$FAIL" 2>&1)"; rc=$?
  chmod 644 "$FAIL/drive_c/windows/system32/d3d11.dll"
  chmod 644 "$SC/Fail.orig/drive_c/windows/system32/d3d11.dll"
  if [[ $rc -ne 0 && ! -e "$FAIL/.macrdna-gaming.state" && ! -e "$FAIL/.macrdna-gaming.backup" ]] && same_tree "$FAIL" "$SC/Fail.orig"; then
    ok "a first enable that fails while backing up leaves no state, backup or temporary file and the bottle untouched"
  else
    bad "a first enable that fails while backing up leaves no state, backup or temporary file and the bottle untouched (rc=$rc)" "$out
$(diff -r "$SC/Fail.orig" "$FAIL" 2>&1)"
  fi
else
  skip "interrupted first enable (cannot make a file unreadable as root)"
fi

# wineserver detection resolves lsof once and passes -n -P to every call
mkdir -p "$BT/lsofbin"
cat > "$BT/lsofbin/lsof" <<'EOF'
#!/usr/bin/env bash
printf '%s\n' "$*" >> "${LSOF_ARGS_LOG:?}"
exit 1
EOF
chmod +x "$BT/lsofbin/lsof"
: > "$BT/lsof.args"
PATH="$BT/lsofbin:$PATH" LSOF_ARGS_LOG="$BT/lsof.args" bottle enable "$SC/NoEol" --dry-run >/dev/null 2>&1
if [[ "$(wc -l < "$BT/lsof.args")" -ge 2 ]] && ! grep -qv -e '^-n -P ' "$BT/lsof.args"; then
  ok "wineserver detection runs lsof with -n -P"
else
  bad "wineserver detection runs lsof with -n -P" "$(cat "$BT/lsof.args")"
fi

# CrossOver's own bottle location when CX_BOTTLE_PATH is unset: the BottlePath preference
# (defaults), then CrossOver.conf, then the stock directory
cat > "$BT/stubbin/defaults" <<'EOF'
#!/usr/bin/env bash
if [[ "$*" == "read com.codeweavers.CrossOver BottlePath" && -n "${DEFAULTS_STUB_OUT:-}" ]]; then printf '%s\n' "$DEFAULTS_STUB_OUT"; exit 0; fi
exit 1
EOF
chmod +x "$BT/stubbin/defaults"
CXH="$BT/cxhome"
CXSUPPORT="$CXH/Library/Application Support/CrossOver"
mkdir -p "$CXSUPPORT/Bottles"
mk_bottle "$CXSUPPORT/Bottles/Stock" bare
mk_bottle "$BT/defaults-bottles/FromDefaults" bare
mk_bottle "$BT/conf-bottles/FromConf" bare
cx_list() { env -u CX_BOTTLE_PATH HOME="$CXH" PATH="$BT/stubbin:$PATH" "$@" "$BS" --prefix "$BP" list; }
out="$(cx_list)"
if [[ "$out" == *Stock* && "$out" != *FromDefaults* && "$out" != *FromConf* ]]; then ok "bottle list falls back to ~/Library/Application Support/CrossOver/Bottles"; else bad "bottle list falls back to ~/Library/Application Support/CrossOver/Bottles" "$out"; fi
printf '%s\r\n' '[General]' 'x = 1' '[crossover] ; prefs' "\"bottlepath\" = \"$BT/conf-bottles\" ; mine" > "$CXSUPPORT/CrossOver.conf"
out="$(cx_list)"
if [[ "$out" == *FromConf* && "$out" != *Stock* ]]; then ok "bottle list follows BottlePath from CrossOver.conf when CX_BOTTLE_PATH is unset"; else bad "bottle list follows BottlePath from CrossOver.conf when CX_BOTTLE_PATH is unset" "$out"; fi
out="$(cx_list DEFAULTS_STUB_OUT="$BT/defaults-bottles")"
if [[ "$out" == *FromDefaults* && "$out" != *FromConf* && "$out" != *Stock* ]]; then ok "bottle list follows the BottlePath preference ahead of CrossOver.conf"; else bad "bottle list follows the BottlePath preference ahead of CrossOver.conf" "$out"; fi
out="$(cx_list DEFAULTS_STUB_OUT="$BT/no-such-dir")"
if [[ "$out" == *FromConf* ]] ; then ok "bottle list ignores a BottlePath preference that is not an existing directory"; else bad "bottle list ignores a BottlePath preference that is not an existing directory" "$out"; fi
out="$(CX_BOTTLE_PATH="$BT/conf-bottles" HOME="$CXH" PATH="$BT/stubbin:$PATH" DEFAULTS_STUB_OUT="$BT/defaults-bottles" "$BS" --prefix "$BP" list)"
if [[ "$out" == *FromConf* && "$out" != *FromDefaults* ]]; then ok "CX_BOTTLE_PATH still wins over CrossOver's BottlePath"; else bad "CX_BOTTLE_PATH still wins over CrossOver's BottlePath" "$out"; fi

# run.sh: --bottle and --wine do not apply to bottle mode
out="$("$GAMING_RUN" --prefix "$BP" --bottle "$BT/x" bottle status 2>&1)"; rc=$?
if [[ $rc -eq 2 && "$out" == *"--bottle does not apply"* ]]; then ok "gaming run.sh --bottle X bottle status is rejected with exit 2"; else bad "gaming run.sh --bottle X bottle status is rejected with exit 2 (rc=$rc)" "$out"; fi
out="$("$GAMING_RUN" --prefix "$BP" --wine /opt/wine/bin/wine bottle status 2>&1)"; rc=$?
if [[ $rc -eq 2 && "$out" == *"--wine does not apply"* ]]; then ok "gaming run.sh --wine X bottle status is rejected with exit 2"; else bad "gaming run.sh --wine X bottle status is rejected with exit 2 (rc=$rc)" "$out"; fi

# run.sh bottle dispatch
out="$("$GAMING_RUN" --prefix "$BP" bottle status "Steam Test" 2>&1)"; rc=$?
if [[ $rc -eq 0 && "$out" == *"Bottle:  Steam Test"* && "$out" == *"R9700:   disabled"* ]]; then ok "gaming run.sh bottle dispatches to bottle.sh"; else bad "gaming run.sh bottle dispatches to bottle.sh (rc=$rc)" "$out"; fi
out="$("$GAMING_RUN" --prefix "$BP" run bottle list 2>&1)"; rc=$?
if [[ $rc -eq 0 && "$out" == *"Steam Test"* ]]; then ok "gaming run.sh run bottle (as macrdna app run forwards it) dispatches to bottle.sh"; else bad "gaming run.sh run bottle (as macrdna app run forwards it) dispatches to bottle.sh (rc=$rc)" "$out"; fi
out="$("$GAMING_RUN" --prefix "$BP" --dry-run bottle enable "Steam Test" 2>&1)"; rc=$?
if [[ $rc -eq 0 && "$out" == *"Would enable"* ]] && same_tree "$STEAM" "$BT/steam.orig"; then ok "gaming run.sh --dry-run bottle enable forwards --dry-run"; else bad "gaming run.sh --dry-run bottle enable forwards --dry-run (rc=$rc)" "$out"; fi
out="$("$GAMING_RUN" --prefix "$BP" --output DP-2 --mode fullscreen bottle enable "Steam Test" 2>&1)"; rc=$?
if [[ $rc -eq 0 ]] && grep -qxF '"MLG_WSI_OUTPUT" = "DP-2"' "$STEAM/cxbottle.conf" && grep -qxF '"MLG_WSI_MODE" = "fullscreen"' "$STEAM/cxbottle.conf"; then ok "gaming run.sh forwards --output and --mode given before bottle"; else bad "gaming run.sh forwards --output and --mode given before bottle (rc=$rc)" "$out"; fi
out="$("$GAMING_RUN" --prefix "$BP" bottle disable "Steam Test" 2>&1)"; rc=$?
if [[ $rc -eq 0 ]] && same_tree "$STEAM" "$BT/steam.orig"; then ok "gaming run.sh bottle disable restores the bottle"; else bad "gaming run.sh bottle disable restores the bottle (rc=$rc)" "$out"; fi
out="$("$GAMING_RUN" bottle --help 2>&1)"; rc=$?
if [[ $rc -eq 0 && "$out" == *"Commands:"* && "$out" == *"enable <bottle>"* ]]; then ok "gaming run.sh bottle --help prints the bottle usage"; else bad "gaming run.sh bottle --help prints the bottle usage (rc=$rc)" "$out"; fi
expect_exit "gaming run.sh bottle without a command exits with 2" 2 "$GAMING_RUN" --prefix "$BP" bottle
out="$("$GAMING_RUN" --help 2>&1)"
if [[ "$out" == *"bottle"*"CrossOver"* ]]; then ok "gaming run.sh --help documents the bottle mode"; else bad "gaming run.sh --help documents the bottle mode" "$out"; fi
unset CX_BOTTLE_PATH CX_LIBVULKAN

# --- 7. macrdna app run/serve gaming through the built CLI -----------------------------
if [[ -x "$ROOT/build/macrdna" ]]; then
  CLI_SDK="$TMP/cli-sdk"
  mkdir -p "$CLI_SDK/bin" "$CLI_SDK/libexec/macrdna/recipes" "$CLI_SDK/apps/gaming/bin"
  CLI_SDK="$(cd "$CLI_SDK" && pwd -P)"   # the CLI reports canonical paths (/var is /private/var on macOS)
  cp "$ROOT/build/macrdna" "$CLI_SDK/bin/macrdna"
  cp -R "$RECIPES/gaming" "$CLI_SDK/libexec/macrdna/recipes/gaming"
  printf '#!/bin/sh\nexit 0\n' > "$CLI_SDK/apps/gaming/bin/macrdna-wine"; chmod +x "$CLI_SDK/apps/gaming/bin/macrdna-wine"
  out="$(in_dir "$TMP" "$CLI_SDK/bin/macrdna" app run gaming -- --dry-run --bottle games/prefix -- game.exe 2>&1)"; rc=$?
  if [[ $rc -eq 0 && "$out" == "WINEPREFIX=$TMP/games/prefix $CLI_SDK/bin/macrdna exec vulkan -- $CLI_SDK/apps/gaming/bin/macrdna-wine game.exe"* ]]; then
    ok "macrdna app run gaming reaches the recipe's run.sh with its options intact"
  else
    bad "macrdna app run gaming reaches the recipe's run.sh with its options intact (rc=$rc)" "$out"
  fi
  expect_exit "macrdna app serve gaming exits with 2" 2 "$CLI_SDK/bin/macrdna" app serve gaming

  # macrdna gaming bench fails cleanly when bench.py is not installed, and routes to <prefix>/apps/gaming/bench/bench.py when present
  out="$("$CLI_SDK/bin/macrdna" gaming bench --help 2>&1)"; rc=$?
  if [[ $rc -eq 1 && "$out" == *"benchmark harness not found"* ]]; then
    ok "macrdna gaming bench fails cleanly when gaming bench is not installed"
  else
    bad "macrdna gaming bench fails cleanly when gaming bench is not installed (rc=$rc)" "$out"
  fi
  mkdir -p "$CLI_SDK/apps/gaming/bench"
  cp "$RECIPES/gaming"/bench*.py "$CLI_SDK/apps/gaming/bench/"
  out="$("$CLI_SDK/bin/macrdna" gaming bench --help 2>&1)"; rc=$?
  if [[ $rc -eq 0 && "$out" == *"macrdna gaming bench"* && "$out" == *"--crossover-app"* ]]; then
    ok "macrdna gaming bench delegates to <prefix>/apps/gaming/bench/bench.py"
  else
    bad "macrdna gaming bench delegates to <prefix>/apps/gaming/bench/bench.py (rc=$rc)" "$out"
  fi
else
  skip "macrdna app run gaming through build/macrdna (build/macrdna is not built)"
fi

# --- 8. install-prefix.sh stages universal RADV libraries --------------------------------
# Throwaway dylibs with arm64 and x86_64 slices, absolute install names, one absolute
# dependency and one absolute rpath stand in for the RADV build output: every slice of
# the staged copies must come out relocated and verified.
if command -v clang >/dev/null 2>&1 && command -v lipo >/dev/null 2>&1 &&
   command -v otool >/dev/null 2>&1 && command -v install_name_tool >/dev/null 2>&1; then
  UX="$TMP/universal"
  UROOT="$UX/universal-root"            # stands in for the macrdna checkout (stages from <root>/build)
  TROOT="$UX/thin-root"                 # the same checkout after a plain arm64 `make radv`
  ULIB="$UROOT/build/radv/install/lib"
  mkdir -p "$UX/src" "$ULIB" "$UROOT/scripts" "$UROOT/packaging/cmake" \
           "$TROOT/build/radv/install/lib" "$TROOT/scripts" "$TROOT/packaging/cmake"
  echo 'int fixture_drm(void) { return 1; }' > "$UX/src/drm.c"
  echo 'extern int fixture_drm(void); int fixture_vk(void) { return fixture_drm(); }' > "$UX/src/vk.c"
  echo 'int fixture_plain(void) { return 2; }' > "$UX/src/plain.c"
  # fat_dylib <out> <source> [clang args...]: a dylib with arm64 and x86_64 slices.
  fat_dylib() {
    local out="$1" src="$2" arch; shift 2
    for arch in arm64 x86_64; do
      clang -arch "$arch" -dynamiclib -mmacosx-version-min=15.0 "$src" -o "$out.$arch" "$@" || return 1
    done
    lipo -create "$out.arm64" "$out.x86_64" -output "$out" && rm -f "$out.arm64" "$out.x86_64"
  }
  build_radv_fixture() {
    local name
    fat_dylib "$ULIB/libdrm_mlg.dylib" "$UX/src/drm.c" -install_name "$ULIB/libdrm_mlg.dylib" || return 1
    fat_dylib "$ULIB/libvulkan_radeon.dylib" "$UX/src/vk.c" "$ULIB/libdrm_mlg.dylib" \
      -Wl,-rpath,"$ULIB" -install_name "$ULIB/libvulkan_radeon.dylib" || return 1
    for name in libmlg_drm libmacrdna_metal libmacrdna_wsi_metal; do
      fat_dylib "$ULIB/$name.dylib" "$UX/src/plain.c" -install_name "$ULIB/$name.dylib" || return 1
    done
    for name in libvulkan_radeon libmacrdna_wsi_metal libdrm_mlg libmlg_drm libmacrdna_metal; do
      lipo -thin arm64 "$ULIB/libmlg_drm.dylib" -output "$TROOT/build/radv/install/lib/$name.dylib" || return 1
    done
    for root in "$UROOT" "$TROOT"; do
      cp "$ROOT/scripts/install-prefix.sh" "$root/scripts/"
      cp "$ROOT/packaging/cmake/macrdnaConfig.cmake.in" "$root/packaging/cmake/"
    done
  }
  # stage_fixture <root> <prefix> [install-prefix.sh args...]
  stage_fixture() {
    local root="$1" prefix="$2"; shift 2
    bash "$root/scripts/install-prefix.sh" --prefix "$prefix" --stage-existing --no-deps --no-symlink --version 0.0.0-test "$@"
  }
  # slices_of <dylib>: its architectures, sorted.
  slices_of() { lipo -archs "$1" 2>/dev/null | tr ' ' '\n' | sort | tr '\n' ' '; }

  if build_radv_fixture 2>"$UX/build.log"; then
    UP="$UX/prefix"
    out="$(stage_fixture "$UROOT" "$UP" --only-extra radv 2>&1)"; rc=$?
    all_universal=1
    for name in libvulkan_radeon libmacrdna_wsi_metal libdrm_mlg libmlg_drm libmacrdna_metal; do
      [[ "$(slices_of "$UP/lib/$name.dylib")" == "arm64 x86_64 " ]] || all_universal=0
    done
    if [[ $rc -eq 0 ]] && (( all_universal )); then
      ok "install-prefix.sh --only-extra radv stages all five universal RADV libraries"
    else
      bad "install-prefix.sh --only-extra radv stages all five universal RADV libraries (rc=$rc)" "$out"
    fi
    relocated=1
    for arch in arm64 x86_64; do
      deps="$(otool -arch "$arch" -L "$UP/lib/libvulkan_radeon.dylib" 2>&1)"
      rpaths="$(otool -arch "$arch" -l "$UP/lib/libvulkan_radeon.dylib" 2>&1 | sed -n 's/^ *path \(.*\) (offset [0-9]*)$/\1/p')"
      [[ "$deps" == *"@rpath/libdrm_mlg.dylib"* && "$deps" != *"$ULIB"* && "$rpaths" == "@loader_path" ]] || relocated=0
    done
    if (( relocated )); then ok "install-prefix.sh relocates the arm64 and the x86_64 slice of a universal dylib"; else bad "install-prefix.sh relocates the arm64 and the x86_64 slice of a universal dylib" "$deps
$rpaths"; fi

    out="$(stage_fixture "$UROOT" "$UX/prefix-flag" --only-extra radv --radv-universal 2>&1)"; rc=$?
    if [[ $rc -eq 0 && "$(slices_of "$UX/prefix-flag/lib/libdrm_mlg.dylib")" == "arm64 x86_64 " ]]; then ok "install-prefix.sh --radv-universal accepts a universal build"; else bad "install-prefix.sh --radv-universal accepts a universal build (rc=$rc)" "$out"; fi

    out="$(stage_fixture "$TROOT" "$UX/prefix-thin-flag" --only-extra radv --radv-universal 2>&1)"; rc=$?
    if [[ $rc -eq 1 && "$out" == *"make radv-universal"* && ! -e "$UX/prefix-thin-flag" ]]; then ok "install-prefix.sh --radv-universal rejects an arm64-only build before staging"; else bad "install-prefix.sh --radv-universal rejects an arm64-only build before staging (rc=$rc)" "$out"; fi

    out="$(stage_fixture "$TROOT" "$UX/prefix-thin" --only-extra radv 2>&1)"; rc=$?
    if [[ $rc -eq 0 && "$(slices_of "$UX/prefix-thin/lib/libvulkan_radeon.dylib")" == "arm64 " && "$(slices_of "$UX/prefix-thin/lib/libdrm_mlg.dylib")" == "arm64 " ]]; then ok "install-prefix.sh keeps staging an arm64-only RADV build"; else bad "install-prefix.sh keeps staging an arm64-only RADV build (rc=$rc)" "$out"; fi

    expect_exit "install-prefix.sh rejects --radv-universal together with --no-radv" 1 \
      stage_fixture "$UROOT" "$UX/prefix-no-radv" --no-radv --radv-universal
  else
    skip "install-prefix.sh universal staging (fixture dylibs could not be built: $(tr '\n' ' ' < "$UX/build.log"))"
  fi
else
  skip "install-prefix.sh universal staging (clang, lipo, otool and install_name_tool are required)"
fi

# --- 9. Gaming bench harness offline tests ----------------------------------------
BENCH_SRC="$RECIPES/gaming"
BENCH_TMP="$TMP/bench-tests"
mkdir -p "$BENCH_TMP"

# (a) --env reserved log-var rejection & --game-arg rejection
for bad_var in "DXVK_LOG_LEVEL=none" "DXVK_LOG_PATH=/tmp" "VKD3D_DEBUG=none" "VKD3D_LOG_FILE=/tmp/v.log" "VKD3D_DISABLE_EXTENSIONS=foo" "PATH=/tmp"; do
  expect_exit "bench.py rejects --env $bad_var with exit 2" 2 \
    python3 -B "$BENCH_SRC/bench.py" --prefix "$MOCK" --env "$bad_var" --dry-run
done
expect_exit "bench.py rejects reserved --game-arg=-dx11 with exit 2" 2 \
  python3 -B "$BENCH_SRC/bench.py" --prefix "$MOCK" --game-arg=-dx11 --dry-run
expect_exit "bench.py rejects reserved --game-arg=/ResX=1920 with exit 2" 2 \
  python3 -B "$BENCH_SRC/bench.py" --prefix "$MOCK" --game-arg=/ResX=1920 --dry-run

# (b) cx_env_quote escaping & environment payload round-trip through Perl shellwords
out="$(python3 -B -c '
import sys
sys.path.insert(0, sys.argv[1])
import bench_session as s
cases = ["A=1", "B=hello world", "C=it'\''s\\here", "D=trailing\\"]
print(" ".join(s.cx_env_quote(c) for c in cases))
' "$BENCH_SRC" 2>&1)"
if command -v perl >/dev/null 2>&1; then
  parsed="$(perl -MText::ParseWords=shellwords -e 'print "$_\n" for shellwords($ARGV[0])' "$out")"
  if [[ "$parsed" == "A=1
B=hello world
C=it's\\here
D=trailing\\" ]]; then
    ok "bench_session.cx_env_quote round-trips spaces, quotes, and backslashes through shellwords"
  else
    bad "bench_session.cx_env_quote round-trips spaces, quotes, and backslashes through shellwords" "$parsed"
  fi
fi

# (c) Mock /macrdna_wsi_stats_<pid> shm parsing + SIGUSR1 diagnostics parsing
cat > "$BENCH_TMP/shm_mock.c" <<'EOF'
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

struct shm_stats {
	uint32_t magic, version, pid, generation, width, height, present_mode, all_zero_copy;
	uint64_t frames_enqueued, frames_presented, frames_dropped, fence_timeouts, drawable_misses, ring_head;
	uint64_t present_ns[1024];
};
_Static_assert(sizeof(struct shm_stats) == 8272, "shm layout");

int main(int argc, char **argv) {
	if (argc != 3) return 2;
	const char *op = argv[1];
	uint32_t pid = (uint32_t)strtoul(argv[2], NULL, 10);
	char name[64];
	snprintf(name, sizeof(name), "/macrdna_wsi_stats_%u", pid);
	if (strcmp(op, "unlink") == 0) {
		shm_unlink(name);
		return 0;
	}
	int fd = shm_open(name, strcmp(op, "init") == 0 ? (O_CREAT | O_EXCL | O_RDWR) : O_RDWR, 0600);
	if (fd < 0) return 1;
	if (strcmp(op, "init") == 0 && ftruncate(fd, (off_t)sizeof(struct shm_stats)) != 0) {
		close(fd);
		return 1;
	}
	struct shm_stats *s = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (s == MAP_FAILED) return 1;
	if (strcmp(op, "init") == 0) {
		memset(s, 0, sizeof(*s));
		s->magic = 0x4D575349u;
		s->version = 1u;
		s->pid = pid;
		s->generation = 2u;
		s->width = 1280u;
		s->height = 800u;
		s->present_mode = 1u;
		s->all_zero_copy = 1u;
		s->frames_enqueued = 1u;
		s->frames_presented = 1u;
		s->ring_head = 1u;
		s->present_ns[0] = 1000000000ULL;
	} else if (strcmp(op, "step") == 0) {
		for (uint64_t i = 1; i < 5; i++)
			s->present_ns[i] = 1000000000ULL + i * 16000000ULL;
		s->frames_enqueued = 5u;
		s->frames_presented = 5u;
		s->ring_head = 5u;
	}
	munmap(s, sizeof(*s));
	return 0;
}
EOF
cc -std=c11 -O2 -Wall -Wextra -Werror "$BENCH_TMP/shm_mock.c" -o "$BENCH_TMP/shm_mock"
out="$(python3 -B -c '
import os, subprocess, sys
sys.path.insert(0, sys.argv[1])
import bench_capture as c

assert c.HDR_SIZE == 80, c.HDR_SIZE
assert c.TOTAL_SIZE == 8272, c.TOTAL_SIZE

helper = sys.argv[2]
pid = os.getpid() + 700000
subprocess.run([helper, "unlink", str(pid)], check=True)
try:
    subprocess.run([helper, "init", str(pid)], check=True)
    s0 = c.snapshot(pid)
    assert s0 is not None and s0["all_zero_copy"] is True and s0["present_mode"] == "MAILBOX"
    s0["mono_ns"] = 1_000_000_000
    win = c.WsiWindow(pid, s0)

    subprocess.run([helper, "step", str(pid)], check=True)
    s1 = c.snapshot(pid)
    assert s1 is not None
    s1["mono_ns"] = 1_064_000_000
    win.add(s1)
    res = win.result()
    assert res["frames_presented"] == 4, res
    assert res["fps"] == 62.5, res
    assert res["frametime_ms"]["p50"] == 16.0, res
    assert res["frametime_ms"]["p95"] == 16.0, res
    assert res["frametime_ms"]["p99"] == 16.0, res
    assert res["all_zero_copy"] is True, res

    diag_sample = (
        "[macrdnad] diagnostics: version=0.1.0 build=abc1234 uptime_ms=5000\n"
        "[macrdnad]   dart: used=1024 KiB ceiling=2097152 KiB pool=3145728 KiB peak=2048 KiB allocs=10 frees=2\n"
        "[macrdnad]   bar0_traps: reads=4 writes=8 irq_ticks=100 irq_handled=5 vm_faults=3\n"
        "[macrdnad]   clients: total=3 active=3\n"
        f"[macrdnad]   client pid={pid} (FactoryGame) gpu=1 pasids=11,12 ioctls=42 cs=9 age_ms=1200\n"
        "[macrdnad]   client pid=99 (explorer.exe) gpu=1 pasids=none ioctls=5 cs=0 age_ms=2000\n"
        "[macrdnad]   client pid=100 (helper) gpu=0 pasids= ioctls=1 cs=0 age_ms=50\n"
    )
    parsed = c.parse_diag(diag_sample)
    assert parsed["build"] == "abc1234"
    assert parsed["dart"]["allocs"] == 10 and parsed["bar0_traps"]["writes"] == 8
    assert parsed["bar0_traps"]["vm_faults"] == 3, parsed["bar0_traps"]
    assert parsed["clients"] == [
        (pid, "FactoryGame", True, 42, 9, 1200),
        (99, "explorer.exe", True, 5, 0, 2000),
        (100, "helper", False, 1, 0, 50),
    ]
    diag_legacy = (
        "[macrdnad] diagnostics: version=0.1.0 build=abc1234 uptime_ms=5000\n"
        "[macrdnad]   dart: used=1024 KiB ceiling=2097152 KiB pool=3145728 KiB peak=2048 KiB allocs=10 frees=2\n"
        "[macrdnad]   bar0_traps: reads=4 writes=8 irq_ticks=100 irq_handled=5\n"
        "[macrdnad]   clients: total=1 active=1\n"
        f"[macrdnad]   client pid={pid} (FactoryGame) gpu=1 ioctls=42 cs=9 age_ms=1200\n"
    )
    parsed_legacy = c.parse_diag(diag_legacy)
    assert parsed_legacy["bar0_traps"]["vm_faults"] == 0, parsed_legacy["bar0_traps"]
    assert parsed_legacy["clients"] == [(pid, "FactoryGame", True, 42, 9, 1200)]

    diag_truncated = (
        "[macrdnad] diagnostics: version=0.1.0 build=abc1234 uptime_ms=5000\n"
        "[macrdnad]   dart: used=1024 KiB ceiling=2097152 KiB pool=3145728 KiB peak=2048 KiB allocs=10 frees=2\n"
        "[macrdnad]   bar0_traps: reads=4 writes=8 irq_ticks=100 irq_handled=5 vm_faults=0\n"
        "[macrdnad]   clients: total=2 active=2\n"
        f"[macrdnad]   client pid={pid} (FactoryGame) gpu=1 pasids=11 ioctls=42 cs=9 age_ms=1200\n"
    )
    try:
        c.parse_diag(diag_truncated)
        raise AssertionError("expected RuntimeError on truncated client rows")
    except RuntimeError as exc:
        assert "client" in str(exc).lower(), exc

    diag_no_clients_hdr = (
        "[macrdnad] diagnostics: version=0.1.0 build=abc1234 uptime_ms=5000\n"
        "[macrdnad]   dart: used=1024 KiB ceiling=2097152 KiB pool=3145728 KiB peak=2048 KiB allocs=10 frees=2\n"
        "[macrdnad]   bar0_traps: reads=4 writes=8 irq_ticks=100 irq_handled=5 vm_faults=0\n"
    )
    try:
        c.parse_diag(diag_no_clients_hdr)
        raise AssertionError("expected RuntimeError on missing clients header")
    except RuntimeError as exc:
        assert "clients" in str(exc).lower(), exc

    diag_bad_bar0_tail = (
        "[macrdnad] diagnostics: version=0.1.0 build=abc1234 uptime_ms=5000\n"
        "[macrdnad]   dart: used=1024 KiB ceiling=2097152 KiB pool=3145728 KiB peak=2048 KiB allocs=10 frees=2\n"
        "[macrdnad]   bar0_traps: reads=4 writes=8 irq_ticks=100 irq_handled=5 vm_faults=\n"
        "[macrdnad]   clients: total=0 active=0\n"
    )
    try:
        c.parse_diag(diag_bad_bar0_tail)
        raise AssertionError("expected RuntimeError on truncated vm_faults token")
    except RuntimeError as exc:
        assert "bar0_traps" in str(exc).lower(), exc
    print("SHM_AND_DIAG_OK")
finally:
    subprocess.run([helper, "unlink", str(pid)], check=False)
' "$BENCH_SRC" "$BENCH_TMP/shm_mock" 2>&1)"
if [[ "$out" == *"SHM_AND_DIAG_OK"* ]]; then
  ok "bench_capture parses mock /macrdna_wsi_stats_<pid> shm and macrdnad SIGUSR1 diagnostics"
else
  bad "bench_capture parses mock /macrdna_wsi_stats_<pid> shm and macrdnad SIGUSR1 diagnostics" "$out"
fi

# (d) bench.py compare mismatch flagging, per-view delta table, and exit 3 on exit_failures
python3 -B - "$BENCH_TMP" <<'PY'
import json, pathlib, sys
root = pathlib.Path(sys.argv[1])
view_pix_base = [100 if (i % 2 == 0) else 200 for i in range(576)]
def make_report(fps_map, build_id, sha_val, env_map, exit_failures):
    views = {}
    for name, fps in fps_map.items():
        views[name] = {
            "fps": fps,
            "present_mode": "MAILBOX",
            "frametime_ms": {"p95": round(1000.0 / fps * 1.1, 2)},
            "view": view_pix_base,
        }
    return {
        "ok": not exit_failures,
        "measurements_ok": True,
        "expected": ["vulkan"],
        "exit_failures": exit_failures,
        "daemon_build_id": build_id,
        "variant": "default",
        "overrides": {"env": env_map, "game_args": []},
        "runtime_sha256": {
            "lib/libvulkan_radeon.dylib": sha_val,
            "lib/libmacrdna_wsi_metal.dylib": "same",
        },
        "scenario": {
            "scene": "factory-fixed",
            "workload": "satisfactory",
            "resolution": [1280, 800],
            "render_scale": 100,
            "warmup": 30,
            "duration": 10,
            "display": 2,
            "foreground": False,
            "diagnostic": False,
            "route": [{"name": "start"}, {"name": "right"}, {"name": "left"}],
        },
        "runs": [
            {
                "api": "vulkan",
                "measurements_ok": True,
                "daemon_build_id": build_id,
                "views": views,
            }
        ],
    }

(root / "base").mkdir()
(root / "cand").mkdir()
(root / "cand_fail").mkdir()
(root / "base/report.json").write_text(json.dumps(make_report(
    {"start": 50.0, "right": 40.0, "left": 45.0}, "buildA", "shaA", {"RADV_DEBUG": "0"}, [])))
(root / "cand/report.json").write_text(json.dumps(make_report(
    {"start": 60.0, "right": 50.0, "left": 54.0}, "buildB", "shaB", {"RADV_DEBUG": "1"}, [])))
(root / "cand_fail/report.json").write_text(json.dumps(make_report(
    {"start": 60.0, "right": 50.0, "left": 54.0}, "buildA", "shaA", {"RADV_DEBUG": "0"}, ["01-vulkan: post-shutdown exit 3"])))
PY
cmp_out="$(python3 -B "$BENCH_SRC/bench.py" --prefix "$MOCK" compare "$BENCH_TMP/base" "$BENCH_TMP/cand" 2>&1)"; cmp_rc=$?
if [[ $cmp_rc -eq 0 && "$cmp_out" == *"MISMATCH daemon_build_id"* && "$cmp_out" == *"MISMATCH runtime_sha256 lib/libvulkan_radeon.dylib"* &&
      "$cmp_out" == *"MISMATCH --env RADV_DEBUG"* && "$cmp_out" == *"start"* && "$cmp_out" == *"right"* && "$cmp_out" == *"left"* &&
      "$cmp_out" == *"+20.00%"* && "$cmp_out" == *"+25.00%"* ]]; then
  ok "bench.py compare flags runtime_sha256/daemon_build_id/--env mismatches and prints per-view delta table"
else
  bad "bench.py compare flags runtime_sha256/daemon_build_id/--env mismatches and prints per-view delta table (rc=$cmp_rc)" "$cmp_out"
fi
expect_exit "bench.py compare exits 3 when exit_failures are present" 3 \
  python3 -B "$BENCH_SRC/bench.py" --prefix "$MOCK" compare --baseline "$BENCH_TMP/base" --candidate "$BENCH_TMP/cand_fail"

# (e) CrossOver Preview detection for ARM64 WoW64 vs Rosetta 2 bottles & --crossover-app
out="$(python3 -B -c '
import pathlib, tempfile, sys
sys.path.insert(0, sys.argv[1])
import bench_fixture as f

with tempfile.TemporaryDirectory() as d:
    root = pathlib.Path(d)
    apps = root / "Apps"
    for bundle in ("CrossOver.app", "CrossOver Preview.app"):
        w = apps / bundle / f.WINE_REL
        w.parent.mkdir(parents=True)
        w.write_text("#!/bin/sh\n")
    bottles = root / "Bottles"
    (bottles / "Steam-ARM").mkdir(parents=True)
    (bottles / "Steam-ARM/cxbottle.conf").write_text("[Bottle]\n\"WineArch\" = \"arm64\"\n")
    (bottles / "Steam-Rosetta").mkdir(parents=True)
    (bottles / "Steam-Rosetta/cxbottle.conf").write_text("[Bottle]\n\"WineArch\" = \"x86_64\"\n")

    w_arm = f.resolve_crossover_wine(bottle="Steam-ARM", env={}, apps_root=apps, bottles_root=bottles)
    w_x86 = f.resolve_crossover_wine(bottle="Steam-Rosetta", env={}, apps_root=apps, bottles_root=bottles)
    w_env = f.resolve_crossover_wine(bottle="Steam-Rosetta", env={"MACRDNA_CROSSOVER_APP": str(apps / "CrossOver Preview.app")}, apps_root=apps, bottles_root=bottles)
    w_arg = f.resolve_crossover_wine(crossover_app=apps / "CrossOver.app", bottle="Steam-ARM", env={"MACRDNA_CROSSOVER_APP": str(apps / "CrossOver Preview.app")}, apps_root=apps, bottles_root=bottles)
    assert "CrossOver Preview.app" in str(w_arm), w_arm
    assert "CrossOver.app" in str(w_x86) and "Preview" not in str(w_x86), w_x86
    assert "CrossOver Preview.app" in str(w_env), w_env
    assert "CrossOver.app" in str(w_arg) and "Preview" not in str(w_arg), w_arg
    print("CROSSOVER_DETECT_OK")
' "$BENCH_SRC" 2>&1)"
if [[ "$out" == *"CROSSOVER_DETECT_OK"* ]]; then
  ok "bench_fixture auto-detects CrossOver Preview for ARM64 WoW64 and honors --crossover-app / MACRDNA_CROSSOVER_APP"
else
  bad "bench_fixture auto-detects CrossOver Preview for ARM64 WoW64 and honors --crossover-app / MACRDNA_CROSSOVER_APP" "$out"
fi
out="$(python3 -B "$BENCH_SRC/bench.py" --prefix "$MOCK" --crossover-app "/Applications/CrossOver Preview.app" --dry-run --json 2>&1)"; rc=$?
if [[ $rc -eq 0 && "$out" == *"/Applications/CrossOver Preview.app/Contents/SharedSupport/CrossOver/bin/wine"* ]]; then
  ok "bench.py --crossover-app --dry-run resolves CrossOver Preview wine path"
else
  bad "bench.py --crossover-app --dry-run resolves CrossOver Preview wine path (rc=$rc)" "$out"
fi

# (f) libraryfolders.vdf Steam library resolution, MACRDNA_BENCH_BASE, and wineserver-arm64 detection
out="$(python3 -B -c '
import os, pathlib, tempfile, sys
sys.path.insert(0, sys.argv[1])
import bench_fixture as f

with tempfile.TemporaryDirectory() as d:
    root = pathlib.Path(d)
    drive = root / "bottle/drive_c"
    ext_lib = root / "ext_steam"
    exe_rel = "FactoryGame/Binaries/Win64/FactoryGameSteam-Win64-Shipping.exe"
    ext_exe = ext_lib / "steamapps/common/Satisfactory" / exe_rel
    ext_exe.parent.mkdir(parents=True)
    ext_exe.write_bytes(b"MZ")
    vdf = drive / "Program Files (x86)/Steam/steamapps/libraryfolders.vdf"
    vdf.parent.mkdir(parents=True)
    win_ext = "Z:" + str(ext_lib).replace("/", "\\\\")
    vdf.write_text(f"\"libraryfolders\"\n{{\n  \"1\" {{ \"path\" \"{win_ext}\" }}\n}}\n")
    found = f.resolve_steam_game_dir(drive, "Satisfactory", exe_rel)
    assert found == ext_lib / "steamapps/common/Satisfactory", found

    bin_dir = root / "cx/bin"
    bin_dir.mkdir(parents=True)
    (bin_dir / "wine").write_text("#!/bin/sh\n")
    (bin_dir / "cxbottle").write_text("#!/bin/sh\necho usage\n")
    os.chmod(bin_dir / "cxbottle", 0o755)
    assert not f._supports_arm64_cxbottle(bin_dir / "wine")
    (bin_dir / "wineserver-arm64").write_text("#!/bin/sh\n")
    assert f._supports_arm64_cxbottle(bin_dir / "wine")
    assert f._wine_path_to_host(r"C:\..\..\etc", drive) is None
    print("FIXTURE_EXTRAS_OK")
' "$BENCH_SRC" 2>&1)"
if [[ "$out" == *"FIXTURE_EXTRAS_OK"* ]]; then
  ok "bench_fixture resolves libraryfolders.vdf external Steam libraries and wineserver-arm64"
else
  bad "bench_fixture resolves libraryfolders.vdf external Steam libraries and wineserver-arm64" "$out"
fi

# (g) bottle.sh sets WINEMSYNC=1 by default and honors --no-msync
msync_bottle="$TMP/msync_bottle"
mkdir -p "$msync_bottle/drive_c/windows/system32" "$msync_bottle/drive_c/windows/syswow64"
printf '[Bottle]\n"WineArch" = "arm64"\n[EnvironmentVariables]\n' > "$msync_bottle/cxbottle.conf"
printf 'WINE REGISTRY Version 2\n' > "$msync_bottle/system.reg"
printf 'WINE REGISTRY Version 2\n' > "$msync_bottle/user.reg"
out_on="$(CX_LIBVULKAN="$MOCK/lib/libvulkan_radeon.dylib" bash "$BS" --prefix "$BP" enable "$msync_bottle" --dry-run 2>&1)"
out_off="$(CX_LIBVULKAN="$MOCK/lib/libvulkan_radeon.dylib" bash "$BS" --prefix "$BP" enable "$msync_bottle" --no-msync --dry-run 2>&1)"
if [[ "$out_on" == *'"WINEMSYNC" = "1"'* && "$out_off" == *'remove WINEMSYNC'* ]]; then
  ok "bottle.sh defaults WINEMSYNC=1 and supports --no-msync"
else
  bad "bottle.sh defaults WINEMSYNC=1 and supports --no-msync" "on=$out_on off=$out_off"
fi
# Live repeat-enable migration (pre-existing state missing WINEMSYNC) and disable restore
out_en="$(CX_LIBVULKAN="$MOCK/lib/libvulkan_radeon.dylib" bash "$BS" --prefix "$BP" enable "$msync_bottle" --force 2>&1)"
# Simulate pre-WINEMSYNC state file by stripping conf WINEMSYNC line and re-enabling
grep -v "conf	WINEMSYNC	" "$msync_bottle/.macrdna-gaming.state" > "$msync_bottle/.macrdna-gaming.state.new"
mv "$msync_bottle/.macrdna-gaming.state.new" "$msync_bottle/.macrdna-gaming.state"
perl -pi -e 's/^"WINEMSYNC" = "1"\n//' "$msync_bottle/cxbottle.conf"
CX_LIBVULKAN="$MOCK/lib/libvulkan_radeon.dylib" bash "$BS" --prefix "$BP" enable "$msync_bottle" --force >/dev/null 2>&1
out_dis="$(bash "$BS" --prefix "$BP" disable "$msync_bottle" --force 2>&1)"
if ! grep -Fq '"WINEMSYNC"' "$msync_bottle/cxbottle.conf"; then
  ok "bottle.sh repeat-enable snapshots newly added WINEMSYNC and disable restores cxbottle.conf"
else
  bad "bottle.sh repeat-enable snapshots newly added WINEMSYNC and disable restores cxbottle.conf" "en=$out_en dis=$out_dis"
fi
out_base="$(MACRDNA_BENCH_BASE="./rel-bench-dir" python3 -B -c 'import sys; sys.path.insert(0, sys.argv[1]); import bench_fixture as f; assert f.BASE.is_absolute(); print("BENCH_BASE_OK")' "$BENCH_SRC" 2>&1)"
if [[ "$out_base" == *"BENCH_BASE_OK"* ]]; then
  ok "bench_fixture resolves relative MACRDNA_BENCH_BASE to an absolute path"
else
  bad "bench_fixture resolves relative MACRDNA_BENCH_BASE to an absolute path" "$out_base"
fi

# (h) Round 1 security & rollback regression tests (M1, M2, L1)
# M1: bottle.sh disable rejects traversal/invalid dll records in .macrdna-gaming.state
#     and symlinked .macrdna-gaming.backup/system32 without touching outside files.
trav_root="$TMP/bottle-traversal-test"
trav_bottle="$trav_root/bottle"
mkdir -p "$trav_bottle/drive_c/windows/system32" "$trav_bottle/drive_c/windows/syswow64"
printf '[Bottle]\n"WineArch" = "win64"\n' > "$trav_bottle/cxbottle.conf"
printf 'WINE REGISTRY Version 2\n' > "$trav_bottle/system.reg"
printf 'WINE REGISTRY Version 2\n' > "$trav_bottle/user.reg"
sentinel_file="$trav_root/keep.dll"
printf 'DO_NOT_TOUCH\n' > "$sentinel_file"
printf 'macrdna-gaming-bottle-state 1\nconf-section\tpresent\t0\nreg-section\tpresent\t0\ndll\t../../..\tkeep.dll\tnew\n' > "$trav_bottle/.macrdna-gaming.state"
out_trav_dry="$(bash "$BS" --prefix "$BP" disable "$trav_bottle" --dry-run --force 2>&1)"; rc_dry=$?
out_trav_real="$(bash "$BS" --prefix "$BP" disable "$trav_bottle" --force 2>&1)"; rc_real=$?
if [[ $rc_dry -ne 0 && $rc_real -ne 0 && -f "$sentinel_file" && "$(cat "$sentinel_file")" == "DO_NOT_TOUCH" ]]; then
  ok "bottle.sh disable rejects path traversal dll records in state file (dry-run and real)"
else
  bad "bottle.sh disable rejects path traversal dll records in state file" "dry=$rc_dry:$out_trav_dry real=$rc_real:$out_trav_real"
fi

# M1 (backup subdir symlink): reject symlinked .macrdna-gaming.backup/system32
bksym_bottle="$TMP/bottle-backup-symlink"
mkdir -p "$bksym_bottle/drive_c/windows/system32" "$bksym_bottle/drive_c/windows/syswow64" "$bksym_bottle/.macrdna-gaming.backup" "$TMP/outside-backup"
printf '[Bottle]\n"WineArch" = "win64"\n' > "$bksym_bottle/cxbottle.conf"
printf 'WINE REGISTRY Version 2\n' > "$bksym_bottle/system.reg"
printf 'WINE REGISTRY Version 2\n' > "$bksym_bottle/user.reg"
printf 'macrdna-gaming-bottle-state 1\nconf-section\tpresent\t0\nreg-section\tpresent\t0\n' > "$bksym_bottle/.macrdna-gaming.state"
ln -s "$TMP/outside-backup" "$bksym_bottle/.macrdna-gaming.backup/system32"
out_bksym="$(bash "$BS" --prefix "$BP" disable "$bksym_bottle" --force 2>&1)"; rc_bksym=$?
if [[ $rc_bksym -ne 0 && "$out_bksym" == *"symbolic link"* ]]; then
  ok "bottle.sh rejects symlinked .macrdna-gaming.backup/system32"
else
  bad "bottle.sh rejects symlinked .macrdna-gaming.backup/system32 (rc=$rc_bksym)" "$out_bksym"
fi

# M2: repeat-enable on bottle that originally lacked [EnvironmentVariables] preserves conf-section=created
nosec_bottle="$TMP/bottle-no-env-section"
mkdir -p "$nosec_bottle/drive_c/windows/system32" "$nosec_bottle/drive_c/windows/syswow64"
printf '[Bottle]\n"WineArch" = "arm64"\n' > "$nosec_bottle/cxbottle.conf"
printf 'WINE REGISTRY Version 2\n' > "$nosec_bottle/system.reg"
printf 'WINE REGISTRY Version 2\n' > "$nosec_bottle/user.reg"
CX_LIBVULKAN="$MOCK/lib/libvulkan_radeon.dylib" bash "$BS" --prefix "$BP" enable "$nosec_bottle" --force >/dev/null 2>&1
grep -v "^conf	WINEMSYNC	" "$nosec_bottle/.macrdna-gaming.state" > "$nosec_bottle/.macrdna-gaming.state.new"
mv "$nosec_bottle/.macrdna-gaming.state.new" "$nosec_bottle/.macrdna-gaming.state"
perl -pi -e 's/^"WINEMSYNC" = "1"\n//' "$nosec_bottle/cxbottle.conf"
CX_LIBVULKAN="$MOCK/lib/libvulkan_radeon.dylib" bash "$BS" --prefix "$BP" enable "$nosec_bottle" --force >/dev/null 2>&1
sec_lines="$(grep -c '^conf-section	' "$nosec_bottle/.macrdna-gaming.state" || true)"
bash "$BS" --prefix "$BP" disable "$nosec_bottle" --force >/dev/null 2>&1
if [[ "$sec_lines" == "1" ]] && ! grep -Fq '[EnvironmentVariables]' "$nosec_bottle/cxbottle.conf"; then
  ok "bottle.sh repeat-enable preserves conf-section=created and removes [EnvironmentVariables] on disable"
else
  bad "bottle.sh repeat-enable preserves conf-section=created and removes [EnvironmentVariables] on disable" "sec_lines=$sec_lines conf=$(cat "$nosec_bottle/cxbottle.conf")"
fi

# L1: macrdna-wine stage_dlls() replaces symlinks without writing through to their targets
sym_root="$TMP/stage-dlls-symlink-test"
mkdir -p "$sym_root/src" "$sym_root/dest"
printf 'NEW_DLL_BYTES\n' > "$sym_root/src/d3d11.dll"
printf 'ORIGINAL_TARGET\n' > "$sym_root/outside.dll"
ln -s "$sym_root/outside.dll" "$sym_root/dest/d3d11.dll"
stage_fn="$(sed -n '/^stage_dlls() {/,/^}/p' "$RECIPES/gaming/install.sh")"
bash -c "set -euo pipefail; die() { echo \"\$*\" >&2; exit 1; }; $stage_fn; stage_dlls \"$sym_root/src\" \"$sym_root/dest\""
if [[ ! -L "$sym_root/dest/d3d11.dll" && "$(cat "$sym_root/dest/d3d11.dll")" == "NEW_DLL_BYTES" && "$(cat "$sym_root/outside.dll")" == "ORIGINAL_TARGET" ]]; then
  ok "macrdna-wine stage_dlls() replaces existing symlinks without modifying their targets"
else
  bad "macrdna-wine stage_dlls() replaces existing symlinks without modifying their targets" "is_link=$(test -L "$sym_root/dest/d3d11.dll" && echo yes || echo no) target=$(cat "$sym_root/outside.dll")"
fi

# --- Summary ----------------------------------------------------------------------
printf '\n%d passed, %d failed\n' "$pass" "$fail"
[[ $fail -eq 0 ]]
