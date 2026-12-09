#!/usr/bin/env bash
#
# tests/test_macrdna_install.sh — offline verification of the installer and
# packaging tooling:
#   - ./install.sh --dry-run planning, flag handling, TinyGPU.zip tamper rejection, and
#     TinyGPU.app signature verification
#   - scripts/render-homebrew-formula.sh (ruby -c, placeholder and input checks)
#   - scripts/macrdna-service.sh --help and plist rendering
#   - scripts/install-release.sh against a local fake release archive
#   - scripts/sign-release.sh ordering and notarization handling (stubbed codesign/xcrun)
#   - scripts/install-prefix.sh --stage-existing output hygiene (when build/macrdnad exists)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

TMP_ROOT="$(mktemp -d "${TMPDIR:-/tmp}/macrdna_install_test.XXXXXX")"
cleanup() { rm -rf "$TMP_ROOT"; }
trap cleanup EXIT

fail() {
  printf 'FAIL: %s\n' "$*" >&2
  exit 1
}

echo "=== test_macrdna_install.sh ==="

# 1. Script syntax and executability
echo "  [1/12] checking script syntax and permissions"
for script in \
  "$ROOT/install.sh" \
  "$ROOT/scripts/sign-release.sh" \
  "$ROOT/scripts/build-pkg.sh" \
  "$ROOT/scripts/render-homebrew-formula.sh" \
  "$ROOT/scripts/macrdna-service.sh" \
  "$ROOT/tests/test_macrdna_install.sh"; do
  bash -n "$script" || fail "bash syntax error in $script"
  [[ -x "$script" ]] || fail "$script is not executable"
done
sh -n "$ROOT/scripts/install-release.sh" || fail "POSIX sh syntax error in scripts/install-release.sh"
[[ -x "$ROOT/scripts/install-release.sh" ]] || fail "scripts/install-release.sh is not executable"
plutil -lint "$ROOT/packaging/macos/entitlements.plist" >/dev/null ||
  fail "packaging/macos/entitlements.plist failed plutil -lint"

# 2. ./install.sh --dry-run (default stack)
echo "  [2/12] testing ./install.sh --dry-run (default: core + Metal + RADV + HIP 7 + HSA)"
dry_default="$(bash "$ROOT/install.sh" --dry-run)"
grep -q "TinyGPU.app" <<<"$dry_default" || fail "default dry-run missing TinyGPU.app"
grep -q "TeamIdentifier=9YG3G8543N" <<<"$dry_default" || fail "default dry-run missing TeamIdentifier"
grep -q "Pinned SHA-256: 0c47285e2232643210555cf30ce08289b9e55da261c300e0c82e8448a359a21f" <<<"$dry_default" ||
  fail "default dry-run missing pinned TinyGPU.zip SHA-256"
grep -q "Runtimes:   radv hip hsa" <<<"$dry_default" || fail "default dry-run should select radv, hip, and hsa"
grep -q "llvm@22" <<<"$dry_default" || fail "default dry-run missing llvm@22"
grep -q "meson" <<<"$dry_default" || fail "default dry-run missing meson"
grep -q "install-prefix.sh" <<<"$dry_default" || fail "default dry-run missing install-prefix.sh"
grep -q "libmacrdna_metal" <<<"$dry_default" || fail "default dry-run missing Metal fabric"
grep -q -- "macrdna -> .*/bin/macrdna" <<<"$dry_default" || fail "default dry-run missing macrdna symlink plan"

# 3. Flag handling
echo "  [3/12] testing install.sh flags (--prefix, --no-hip, --no-radv, --no-hsa, --with-hsa, --no-deps)"
dry_min="$(bash "$ROOT/install.sh" --dry-run --no-hip --no-radv --no-hsa --prefix "$TMP_ROOT/pfx" --no-symlink)"
grep -q "Runtimes:   none" <<<"$dry_min" || fail "--no-hip --no-radv --no-hsa should select no runtimes"
grep -q -- "--no-hsa" <<<"$dry_min" || fail "--no-hsa not forwarded to install-prefix.sh"
grep -q "Prefix:     $TMP_ROOT/pfx" <<<"$dry_min" || fail "--prefix not honored"
grep -q "disabled (--no-symlink)" <<<"$dry_min" || fail "--no-symlink not honored"
if grep -q "llvm@22\|meson" <<<"$dry_min"; then fail "--no-hip --no-radv --no-hsa must not require llvm@22 or meson"; fi
dry_hsa="$(bash "$ROOT/install.sh" --dry-run --no-hip --no-radv --with-hsa)"
grep -q "Runtimes:   hsa" <<<"$dry_hsa" || fail "--with-hsa should select hsa"
if grep -q -- "--no-hsa" <<<"$dry_hsa"; then fail "--with-hsa should not forward --no-hsa"; fi
dry_nodeps="$(bash "$ROOT/install.sh" --dry-run --no-deps)"
grep -q "skipped (--no-deps)" <<<"$dry_nodeps" || fail "--no-deps not honored"
bash "$ROOT/install.sh" --help | grep -q -- "--no-hsa" || fail "install.sh --help missing --no-hsa"
bash "$ROOT/install.sh" --help | grep -q -- "--with-hsa" || fail "install.sh --help missing --with-hsa"
bash "$ROOT/install.sh" --help | grep -q -- "--no-register" || fail "install.sh --help missing --no-register"
dry_noreg="$(bash "$ROOT/install.sh" --dry-run --no-register)"
grep -q "skipped (--no-register)" <<<"$dry_noreg" || fail "install.sh --no-register not honored in dry-run"
dry_universal="$(bash "$ROOT/install.sh" --dry-run --radv-universal)"
grep -q -- "--radv-universal" <<<"$dry_universal" || fail "--radv-universal not forwarded to install-prefix.sh"
bash "$ROOT/install.sh" --help | grep -q -- "--radv-universal" || fail "install.sh --help missing --radv-universal"
dry_default_args="$(grep "Stage cmd:" <<<"$dry_default")"
if grep -q -- "--radv-universal" <<<"$dry_default_args"; then fail "default dry-run must not forward --radv-universal"; fi
set +e
universal_err="$(bash "$ROOT/install.sh" --dry-run --no-radv --radv-universal 2>&1)"
universal_rc=$?
set -e
[[ "$universal_rc" -eq 2 ]] || fail "--no-radv --radv-universal should exit 2 (got $universal_rc)"
grep -q -- "--radv-universal needs the radv runtime" <<<"$universal_err" || fail "--no-radv --radv-universal missing clear error"
if bash "$ROOT/install.sh" --bogus >/dev/null 2>&1; then fail "install.sh should reject unknown options"; fi
if bash "$ROOT/install.sh" --prefix >/dev/null 2>&1; then fail "install.sh should reject --prefix without a value"; fi

# Tampered TinyGPU.zip must be rejected before extraction and leak no temp dirs.
FAKE_TINYGPU_ZIP="$TMP_ROOT/fake-TinyGPU.zip"
printf 'tampered TinyGPU.zip payload\n' > "$FAKE_TINYGPU_ZIP"
TINYGPU_TMP_SANDBOX="$TMP_ROOT/tinygpu-tmp"
mkdir -p "$TINYGPU_TMP_SANDBOX"
TAMPER_TINYGPU_APP="$TMP_ROOT/TamperTinyGPU.app"
if tiny_out="$(TMPDIR="$TINYGPU_TMP_SANDBOX" \
    MACRDNA_TINYGPU_APP="$TAMPER_TINYGPU_APP" \
    MACRDNA_TINYGPU_ZIP_URL="file://$FAKE_TINYGPU_ZIP" \
    bash "$ROOT/install.sh" --no-hip --no-radv --no-symlink --prefix "$TMP_ROOT/tiny-prefix" 2>&1)"; then
  fail "install.sh should reject tampered TinyGPU.zip payload"
fi
grep -q "TinyGPU.zip SHA-256 mismatch" <<<"$tiny_out" || fail "expected TinyGPU.zip SHA-256 mismatch, got: $tiny_out"
[[ ! -e "$TAMPER_TINYGPU_APP" ]] || fail "install.sh must not install TinyGPU.app on SHA-256 mismatch"
[[ -z "$(ls -A "$TINYGPU_TMP_SANDBOX")" ]] || fail "install.sh leaked temp dir on TinyGPU.zip SHA-256 mismatch"
[[ ! -e "$TMP_ROOT/tiny-prefix" ]] || fail "install.sh must not stage a prefix after a failed TinyGPU.zip check"

# verify_tinygpu_signature must read all of `codesign -dv` before it matches the TeamIdentifier.
# Under pipefail, `codesign ... | grep -q` lets grep exit on the match while codesign is still
# writing: codesign dies of SIGPIPE and a genuine TinyGPU.app is rejected as a TeamIdentifier
# mismatch. The stand-in codesign prints the TeamIdentifier first and more output than a pipe
# holds after it, so a streaming match breaks the pipe on every run. install.sh's own function
# runs against it, under the default bash and the stock /bin/bash.
SIGCHK="$TMP_ROOT/tinygpu-signature"
mkdir -p "$SIGCHK"
cat > "$SIGCHK/codesign" <<'STUBEOF'
#!/bin/bash
[[ "$1" != --verify ]] || exit 0
[[ -z "${STUB_DV_FAIL:-}" ]] || { echo "codesign: stand-in failure" >&2; exit 1; }
{
  echo "Executable=$3/Contents/MacOS/TinyGPU"
  echo "TeamIdentifier=${STUB_TEAM_ID:?}"
  head -c 262144 /dev/zero | tr '\0' x
  echo
} >&2
STUBEOF
chmod +x "$SIGCHK/codesign"
sed -n '/^verify_tinygpu_signature() {$/,/^}$/p' "$ROOT/install.sh" |
  sed "s|/usr/bin/codesign|$SIGCHK/codesign|g" > "$SIGCHK/verify.sh"
grep -qF "$SIGCHK/codesign -dv" "$SIGCHK/verify.sh" || fail "could not extract verify_tinygpu_signature from install.sh"
# verify_signature <shell> <TeamIdentifier the stand-in reports>: run install.sh's check.
verify_signature() {
  # shellcheck disable=SC2016
  STUB_TEAM_ID="$2" "$1" -c '
    set -euo pipefail
    die() { printf "install.sh: error: %s\n" "$*" >&2; exit 1; }
    TINYGPU_TEAM_ID=9YG3G8543N
    source "$1"
    verify_tinygpu_signature "$2"
  ' _ "$SIGCHK/verify.sh" "$SIGCHK/TinyGPU.app" 2>&1
}
for sig_shell in bash /bin/bash; do
  sig_out="$(verify_signature "$sig_shell" 9YG3G8543N)" ||
    fail "$sig_shell: verify_tinygpu_signature rejected a matching TeamIdentifier followed by long codesign output: $sig_out"
  if sig_out="$(verify_signature "$sig_shell" ABCDE12345)"; then
    fail "$sig_shell: verify_tinygpu_signature accepted a different TeamIdentifier"
  fi
  grep -q "TeamIdentifier mismatch" <<<"$sig_out" || fail "$sig_shell: expected a TeamIdentifier mismatch, got: $sig_out"
  if sig_out="$(verify_signature "$sig_shell" 9YG3G8543N_EXTRA)"; then
    fail "$sig_shell: verify_tinygpu_signature accepted a substring TeamIdentifier match"
  fi
  grep -q "TeamIdentifier mismatch" <<<"$sig_out" || fail "$sig_shell: expected a TeamIdentifier mismatch on suffix, got: $sig_out"
  if sig_out="$(STUB_DV_FAIL=1 verify_signature "$sig_shell" 9YG3G8543N)"; then
    fail "$sig_shell: verify_tinygpu_signature accepted a bundle whose codesign inspection failed"
  fi
  grep -q "codesign inspection failed" <<<"$sig_out" || fail "$sig_shell: expected a codesign inspection failure, got: $sig_out"
done

# 4. Homebrew formula rendering
echo "  [4/12] testing scripts/render-homebrew-formula.sh"
SHA="$(printf 'macrdna' | shasum -a 256 | awk '{print $1}')"
SHA_UPPER="$(printf '%s' "$SHA" | tr '[:lower:]' '[:upper:]')"
RENDERED="$TMP_ROOT/Formula/macrdna.rb"
bash "$ROOT/scripts/render-homebrew-formula.sh" \
  --version "0.1.0-test" --sha256 "$SHA_UPPER" --output "$RENDERED"
[[ -f "$RENDERED" ]] || fail "rendered Homebrew formula missing"
if grep -qE '@[A-Z0-9_]+@' "$RENDERED"; then fail "rendered formula still contains @...@ placeholders"; fi
grep -q 'version "0.1.0-test"' "$RENDERED" || fail "rendered formula missing version"
grep -q 'releases/download/v0.1.0-test/macrdna-0.1.0-test-macos-arm64.tar.gz' "$RENDERED" ||
  fail "rendered formula missing expected release url"
grep -q "sha256 \"${SHA}\"" "$RENDERED" || fail "rendered formula missing lowercase sha256"
grep -q 'depends_on macos: :sequoia' "$RENDERED" || fail "rendered formula missing depends_on macos: :sequoia"
grep -q 'license :cannot_represent' "$RENDERED" || fail "rendered formula missing license :cannot_represent"
grep -q 'class Macrdna < Formula' "$RENDERED" || fail "rendered formula missing class Macrdna"
grep -q 'macrdna_radeon_icd.json' "$RENDERED" || fail "rendered formula missing Vulkan ICD registration"
grep -q 'lib/"pkgconfig"' "$RENDERED" || fail "rendered formula missing pkg-config registration"
grep -q 'lib/"cmake/macrdna"' "$RENDERED" || fail "rendered formula missing CMake registration"
if command -v ruby >/dev/null 2>&1; then
  ruby -c "$RENDERED" >/dev/null || fail "rendered formula failed ruby -c"
fi
[[ ! -e "$ROOT/packaging/homebrew/macrdna.rb" ]] || fail "placeholder packaging/homebrew/macrdna.rb must not be checked in"
RENDERED_STDOUT="$TMP_ROOT/macrdna_stdout.rb"
bash "$ROOT/scripts/render-homebrew-formula.sh" --version "0.1.0-test" --sha256 "$SHA" > "$RENDERED_STDOUT"
cmp -s "$RENDERED" "$RENDERED_STDOUT" || fail "stdout render differs from --output file"
REPO_FORMULA="$TMP_ROOT/macrdna_repo.rb"
bash "$ROOT/scripts/render-homebrew-formula.sh" \
  --version "0.1.0-test" --sha256 "$SHA" --repo "example-org/macrdna" > "$REPO_FORMULA"
grep -q 'homepage "https://github.com/example-org/macrdna"' "$REPO_FORMULA" || fail "--repo missing from homepage"
for bad_repo in "macrdna" "a/b/c" "../foo" "owner/.." "/macrdna" "owner/" 'owner/ma|crdna' 'own"er/macrdna' ""; do
  if bash "$ROOT/scripts/render-homebrew-formula.sh" --version "0.1.0" --sha256 "$SHA" --repo "$bad_repo" >/dev/null 2>&1; then
    fail "render-homebrew-formula should reject invalid repo '$bad_repo'"
  fi
done
for bad_ver in "v0.1.0" "0.1" "not-a-version" "1.2.3+build" "1.2.3-" ""; do
  if bash "$ROOT/scripts/render-homebrew-formula.sh" --version "$bad_ver" --sha256 "$SHA" >/dev/null 2>&1; then
    fail "render-homebrew-formula should reject invalid version '$bad_ver'"
  fi
done
for bad_sha in "deadbeef" "$(printf 'z%.0s' {1..64})" "${SHA}0" ""; do
  if bash "$ROOT/scripts/render-homebrew-formula.sh" --version "0.1.0" --sha256 "$bad_sha" >/dev/null 2>&1; then
    fail "render-homebrew-formula should reject invalid sha256 '$bad_sha'"
  fi
done
BAD_TEMPLATE="$TMP_ROOT/bad.rb.in"
printf 'class Bad < Formula\n  url "@UNREPLACED_TOKEN@"\nend\n' > "$BAD_TEMPLATE"
if bash "$ROOT/scripts/render-homebrew-formula.sh" --version "0.1.0" --sha256 "$SHA" --template "$BAD_TEMPLATE" >/dev/null 2>&1; then
  fail "render-homebrew-formula should reject template with unreplaced placeholders"
fi

# 5. launchd service helper
echo "  [5/12] testing scripts/macrdna-service.sh (--help, render)"
svc_help="$(bash "$ROOT/scripts/macrdna-service.sh" --help)"
grep -q "com.macrdna.macrdnad\|macrdnad" <<<"$svc_help" || fail "macrdna-service.sh --help missing macrdnad"
for sub in install uninstall start stop restart status logs render; do
  grep -qE "^  $sub " <<<"$svc_help" || fail "macrdna-service.sh --help missing '$sub'"
done
if bash "$ROOT/scripts/macrdna-service.sh" bogus >/dev/null 2>&1; then fail "macrdna-service.sh should reject unknown commands"; fi
FAKE_DAEMON="$TMP_ROOT/fake-macrdnad"
printf '#!/bin/sh\nexit 0\n' > "$FAKE_DAEMON"
chmod +x "$FAKE_DAEMON"
PLIST_OUT="$TMP_ROOT/rendered.plist"
bash "$ROOT/scripts/macrdna-service.sh" render --macrdnad "$FAKE_DAEMON" --socket "/tmp/a&b.sock" \
  --device "pci:1002:7551" --power-limit 250 --no-overdrive > "$PLIST_OUT"
plutil -lint "$PLIST_OUT" >/dev/null || fail "rendered plist failed plutil -lint"
if grep -qE '@[A-Z_]+@' "$PLIST_OUT"; then fail "rendered plist still contains placeholders"; fi
grep -q '<string>com.macrdna.macrdnad</string>' "$PLIST_OUT" || fail "rendered plist missing label"
grep -q "<string>$FAKE_DAEMON</string>" "$PLIST_OUT" || fail "rendered plist missing macrdnad path"
grep -q '/tmp/a&amp;b.sock' "$PLIST_OUT" || fail "rendered plist did not XML-escape the socket path"
grep -q '<string>pci:1002:7551</string>' "$PLIST_OUT" || fail "rendered plist missing --device"
grep -q '<string>--no-overdrive</string>' "$PLIST_OUT" || fail "rendered plist missing --no-overdrive"

# 6. Binary release installer against a local fake release
echo "  [6/12] testing scripts/install-release.sh (rendered, relative prefix, upgrade, dangling symlink, tamper)"
REL_VER="0.1.0-test"
REL_NAME="macrdna-${REL_VER}-macos-arm64"
REL_DIST="$TMP_ROOT/dist"
mkdir -p "$REL_DIST" "$TMP_ROOT/archive_src/$REL_NAME/bin"
cat > "$TMP_ROOT/archive_src/$REL_NAME/bin/macrdna" <<EOF
#!/bin/sh
if [ "\${1:-}" = "sdk" ] && [ "\${2:-}" = "register" ] && [ -n "\${TEST_REG_LOG:-}" ]; then
  printf 'registered\n' >> "\$TEST_REG_LOG"
fi
echo "macrdna ${REL_VER}"
EOF
chmod +x "$TMP_ROOT/archive_src/$REL_NAME/bin/macrdna"
COPYFILE_DISABLE=1 tar -czf "$REL_DIST/$REL_NAME.tar.gz" -C "$TMP_ROOT/archive_src" "$REL_NAME"
(cd "$REL_DIST" && shasum -a 256 "$REL_NAME.tar.gz" > SHA256SUMS)

RENDERED_INSTALL="$TMP_ROOT/release-install.sh"
sed -e "s|@VERSION@|$REL_VER|g" -e 's|@GITHUB_REPO@|example-org/macrdna|g' \
  "$ROOT/scripts/install-release.sh" > "$RENDERED_INSTALL"
sh -n "$RENDERED_INSTALL" || fail "rendered install-release.sh failed sh -n"
if grep -qE '@[A-Z0-9_]+@' "$RENDERED_INSTALL"; then fail "rendered install-release.sh still has placeholders"; fi
rel_dry="$(sh "$RENDERED_INSTALL" --dry-run)"
grep -q "$REL_NAME.tar.gz" <<<"$rel_dry" || fail "release dry-run missing archive name"
grep -q "macrdna sdk register" <<<"$rel_dry" || fail "release dry-run missing discovery registration plan"
rel_dry_noreg="$(sh "$RENDERED_INSTALL" --dry-run --no-register)"
grep -q "skipped (--no-register)" <<<"$rel_dry_noreg" || fail "release --no-register not honored in dry-run"

REL_BIN="$TMP_ROOT/rel_bin"
mkdir -p "$TMP_ROOT/rel_cwd" "$REL_BIN" "$TMP_ROOT/dummy_dir"
ln -s "$TMP_ROOT/dummy_dir" "$REL_BIN/macrdna"
REL_REG_LOG="$TMP_ROOT/rel_reg.log"
(cd "$TMP_ROOT/rel_cwd" && \
  TEST_REG_LOG="$REL_REG_LOG" \
  MACRDNA_RELEASE_BASE_URL="file://$REL_DIST" \
  sh "$RENDERED_INSTALL" --prefix "./rel_prefix" --bin-dir "$REL_BIN" >/dev/null)
[[ -s "$REL_REG_LOG" ]] || fail "install-release.sh did not invoke 'macrdna sdk register' by default"
REL_NOREG_LOG="$TMP_ROOT/rel_noreg.log"
TEST_REG_LOG="$REL_NOREG_LOG" MACRDNA_RELEASE_BASE_URL="file://$REL_DIST" \
  sh "$RENDERED_INSTALL" --prefix "$TMP_ROOT/rel_noreg_prefix" --no-symlink --no-register >/dev/null
[[ ! -e "$REL_NOREG_LOG" ]] || fail "install-release.sh --no-register must skip 'macrdna sdk register'"
REL_PREFIX="$TMP_ROOT/rel_cwd/rel_prefix"
[[ -L "$REL_BIN/macrdna" ]] || fail "install-release.sh did not create symlink"
[[ "$(readlink "$REL_BIN/macrdna")" == /* ]] || fail "relative --prefix produced non-absolute symlink target"
[[ ! -e "$TMP_ROOT/dummy_dir/macrdna" ]] || fail "ln -sfn followed existing directory symlink"
grep -q "$REL_VER" <<<"$("$REL_BIN/macrdna")" || fail "installed release binary output mismatch"
MACRDNA_RELEASE_BASE_URL="file://$REL_DIST" \
  sh "$RENDERED_INSTALL" --prefix "$REL_PREFIX" --bin-dir "$REL_BIN" >/dev/null
[[ -x "$REL_PREFIX/bin/macrdna" ]] || fail "in-place upgrade lost bin/macrdna"

DANGLING_PREFIX="$TMP_ROOT/dangling_prefix"
ln -s "$TMP_ROOT/does_not_exist" "$DANGLING_PREFIX"
MACRDNA_RELEASE_BASE_URL="file://$REL_DIST" \
  sh "$RENDERED_INSTALL" --prefix "$DANGLING_PREFIX" --no-symlink >/dev/null
[[ -d "$DANGLING_PREFIX" && ! -L "$DANGLING_PREFIX" && -x "$DANGLING_PREFIX/bin/macrdna" ]] ||
  fail "install-release.sh did not replace dangling symlink prefix"

TAMPER_DIST="$TMP_ROOT/tamper_dist"
mkdir -p "$TAMPER_DIST"
cp "$REL_DIST/SHA256SUMS" "$TAMPER_DIST/SHA256SUMS"
printf 'tampered release archive\n' > "$TAMPER_DIST/$REL_NAME.tar.gz"
REL_TMP_SANDBOX="$TMP_ROOT/rel_tmp_sandbox"
mkdir -p "$REL_TMP_SANDBOX"
if rel_bad_out="$(TMPDIR="$REL_TMP_SANDBOX" MACRDNA_RELEASE_BASE_URL="file://$TAMPER_DIST" \
    sh "$RENDERED_INSTALL" --prefix "$TMP_ROOT/tamper_prefix" --no-symlink 2>&1)"; then
  fail "install-release.sh should reject a tampered archive"
fi
grep -q "SHA-256 mismatch" <<<"$rel_bad_out" || fail "expected SHA-256 mismatch, got: $rel_bad_out"
[[ ! -e "$TMP_ROOT/tamper_prefix" ]] || fail "install-release.sh must not create the prefix on SHA-256 mismatch"
[[ -z "$(ls -A "$REL_TMP_SANDBOX")" ]] || fail "install-release.sh leaked temp dir on SHA-256 mismatch"
if sh "$ROOT/scripts/install-release.sh" --version "../bad" --dry-run >/dev/null 2>&1; then
  fail "install-release.sh should reject an invalid version"
fi
if MACRDNA_REPO="../evil" sh "$ROOT/scripts/install-release.sh" --version "0.1.0" --dry-run >/dev/null 2>&1; then
  fail "install-release.sh should reject an invalid MACRDNA_REPO"
fi

# 7. Release signing helper (stubbed codesign/xcrun)
echo "  [7/12] testing scripts/sign-release.sh (dylib-first order, entitlements, notarytool handling)"
bash "$ROOT/scripts/sign-release.sh" --help >/dev/null || fail "sign-release.sh --help failed"
SIGN_SRC="$TMP_ROOT/sign_src"
SIGN_TOP="$SIGN_SRC/macrdna-0.1.0-test-macos-arm64"
mkdir -p "$SIGN_TOP/bin" "$SIGN_TOP/lib" "$SIGN_TOP/share"
cp /bin/echo "$SIGN_TOP/bin/macrdna-fake"
printf 'int macrdna_fake(void){return 0;}\n' > "$SIGN_SRC/fake.c"
clang -dynamiclib -o "$SIGN_TOP/lib/libfake.dylib" "$SIGN_SRC/fake.c"
: > "$SIGN_TOP/share/kernel.metallib"
SIGN_DIST="$TMP_ROOT/sign_dist"
mkdir -p "$SIGN_DIST"
SIGN_ARCHIVE="$SIGN_DIST/macrdna-0.1.0-test-macos-arm64.tar.gz"
COPYFILE_DISABLE=1 tar -czf "$SIGN_ARCHIVE" -C "$SIGN_SRC" "macrdna-0.1.0-test-macos-arm64"
if bash "$ROOT/scripts/sign-release.sh" --dir "$SIGN_TOP" --identity "-" >/dev/null 2>&1; then
  fail "sign-release.sh must reject ad-hoc '-' signing identity"
fi

SIGN_STUB_DIR="$TMP_ROOT/sign_stubs"
mkdir -p "$SIGN_STUB_DIR"
CODESIGN_LOG="$SIGN_STUB_DIR/codesign.log"
XCRUN_LOG="$SIGN_STUB_DIR/xcrun.log"
cat > "$SIGN_STUB_DIR/fake-codesign" <<'STUBEOF'
#!/usr/bin/env bash
set -euo pipefail
printf '%s\n' "$*" >> "$FAKE_CODESIGN_LOG"
for a in "$@"; do
  if [[ "$a" == "-dvv" ]]; then
    cat >&2 <<'DVEOF'
Executable=/tmp/fake
CodeDirectory v=20500 size=100 flags=0x10000(runtime) hashes=1+2 location=embedded
Authority=Developer ID Application: Test Signer (TEAM123456)
Timestamp=Dec 6, 2026 at 12:00:00 PM
DVEOF
    exit 0
  fi
done
exit 0
STUBEOF
cat > "$SIGN_STUB_DIR/fake-xcrun" <<'STUBEOF'
#!/usr/bin/env bash
set -euo pipefail
printf '%s\n' "$*" >> "$FAKE_XCRUN_LOG"
if [[ "$1" == "notarytool" && "$2" == "submit" ]]; then
  if [[ -n "${FAKE_NOTARY_RAW_OUTPUT:-}" ]]; then
    printf '%s\n' "$FAKE_NOTARY_RAW_OUTPUT"
    exit 1
  fi
  status="${FAKE_NOTARY_STATUS:-Accepted}"
  printf '{"id":"sub-test-123","status":"%s","message":"mock result"}\n' "$status"
  [[ "$status" == "Accepted" ]] && exit 0
  exit 1
fi
if [[ "$1" == "notarytool" && "$2" == "log" ]]; then
  printf '{"issues":[]}\n'
  exit 0
fi
exit 1
STUBEOF
chmod +x "$SIGN_STUB_DIR/fake-codesign" "$SIGN_STUB_DIR/fake-xcrun"
FAKE_KEY="$SIGN_STUB_DIR/AuthKey.p8"
printf 'fake-key\n' > "$FAKE_KEY"
SIGN_TMP_SANDBOX="$TMP_ROOT/sign_tmp_sandbox"
mkdir -p "$SIGN_TMP_SANDBOX"

TMPDIR="$SIGN_TMP_SANDBOX" \
  MACRDNA_CODESIGN_BIN="$SIGN_STUB_DIR/fake-codesign" \
  MACRDNA_XCRUN_BIN="$SIGN_STUB_DIR/fake-xcrun" \
  FAKE_CODESIGN_LOG="$CODESIGN_LOG" FAKE_XCRUN_LOG="$XCRUN_LOG" \
  bash "$ROOT/scripts/sign-release.sh" \
    --archive "$SIGN_ARCHIVE" \
    --identity "Developer ID Application: Test Signer (TEAM123456)" \
    --notarize --notary-key "$FAKE_KEY" --notary-key-id "TESTKEY123" >/dev/null
[[ -z "$(ls -A "$SIGN_TMP_SANDBOX")" ]] || fail "sign-release.sh leaked temp dir after success"
(cd "$SIGN_DIST" && shasum -a 256 -c SHA256SUMS >/dev/null) || fail "sign-release.sh did not refresh SHA256SUMS"

python3 - "$CODESIGN_LOG" "$XCRUN_LOG" <<'PYEOF'
import sys
cs = [l.strip() for l in open(sys.argv[1], encoding="utf-8") if l.strip()]
sign = [l for l in cs if "--force --options runtime --timestamp --sign" in l]
dylibs = [i for i, l in enumerate(sign) if ".dylib" in l]
execs = [i for i, l in enumerate(sign) if ".dylib" not in l]
assert dylibs and execs, f"expected dylib and executable sign calls: {sign}"
assert max(dylibs) < min(execs), f"dylibs must be signed before executables: {sign}"
for i in dylibs:
    assert "--entitlements" not in sign[i], f"dylib must not get entitlements: {sign[i]}"
for i in execs:
    assert "--entitlements" in sign[i], f"executable missing entitlements: {sign[i]}"
for l in sign:
    assert ".metallib" not in l, f"metallib must not be signed: {l}"
xc = [l.strip() for l in open(sys.argv[2], encoding="utf-8") if l.strip()]
assert len(xc) == 1 and "notarytool submit" in xc[0], f"unexpected xcrun calls: {xc}"
PYEOF

: > "$XCRUN_LOG"
if TMPDIR="$SIGN_TMP_SANDBOX" \
    MACRDNA_CODESIGN_BIN="$SIGN_STUB_DIR/fake-codesign" \
    MACRDNA_XCRUN_BIN="$SIGN_STUB_DIR/fake-xcrun" \
    FAKE_CODESIGN_LOG="$CODESIGN_LOG" FAKE_XCRUN_LOG="$XCRUN_LOG" FAKE_NOTARY_STATUS="Invalid" \
    bash "$ROOT/scripts/sign-release.sh" \
      --archive "$SIGN_ARCHIVE" \
      --identity "Developer ID Application: Test Signer (TEAM123456)" \
      --notarize --notary-key "$FAKE_KEY" --notary-key-id "TESTKEY123" \
      --notary-issuer "00000000-0000-0000-0000-000000000000" >/dev/null 2>&1; then
  fail "sign-release.sh must fail when notarytool reports status=Invalid"
fi
grep -q "notarytool log sub-test-123" "$XCRUN_LOG" || fail "sign-release.sh did not fetch the notarytool log on failure"
grep -q -- "--issuer 00000000-0000-0000-0000-000000000000" "$XCRUN_LOG" || fail "sign-release.sh did not forward --notary-issuer"
[[ -z "$(ls -A "$SIGN_TMP_SANDBOX")" ]] || fail "sign-release.sh leaked temp dir after failed notarization"

# Non-JSON notarytool transport/auth error must fail cleanly (no Python traceback) and leak zero temp dirs
: > "$XCRUN_LOG"
FAKE_KEYCHAIN="$SIGN_STUB_DIR/fake.keychain-db"
: > "$FAKE_KEYCHAIN"
raw_err_out="$TMP_ROOT/notary_raw_err.log"
if TMPDIR="$SIGN_TMP_SANDBOX" \
    MACRDNA_CODESIGN_BIN="$SIGN_STUB_DIR/fake-codesign" \
    MACRDNA_XCRUN_BIN="$SIGN_STUB_DIR/fake-xcrun" \
    FAKE_CODESIGN_LOG="$CODESIGN_LOG" FAKE_XCRUN_LOG="$XCRUN_LOG" \
    FAKE_NOTARY_RAW_OUTPUT="Error: HTTP 401 unauthorized" \
    bash "$ROOT/scripts/sign-release.sh" \
      --archive "$SIGN_ARCHIVE" \
      --identity "Developer ID Application: Test Signer (TEAM123456)" \
      --notarize --notary-profile "macrdna-notary" --keychain "$FAKE_KEYCHAIN" >"$raw_err_out" 2>&1; then
  fail "sign-release.sh must fail when notarytool returns non-JSON error"
fi
grep -q "status=parse_error, id=unknown): Error: HTTP 401 unauthorized" "$raw_err_out" ||
  fail "sign-release.sh did not report parse_error cleanly on non-JSON notarytool output"
! grep -q "Traceback" "$raw_err_out" || fail "sign-release.sh leaked a Python traceback on non-JSON notarytool output"
! grep -q "notarytool log" "$XCRUN_LOG" || fail "sign-release.sh unexpectedly called notarytool log without submission id"
grep -q -- "--keychain-profile macrdna-notary --keychain $FAKE_KEYCHAIN" "$XCRUN_LOG" ||
  fail "sign-release.sh did not forward --keychain with --notary-profile"
[[ -z "$(ls -A "$SIGN_TMP_SANDBOX")" ]] || fail "sign-release.sh leaked temp dir after non-JSON notarization failure"

# 8. install-prefix.sh --stage-existing output hygiene
echo "  [8/12] verifying scripts/install-prefix.sh --stage-existing stages clean public SDK files"
if [[ ! -f "$ROOT/scripts/install-prefix.sh" ]]; then
  echo "    SKIP: scripts/install-prefix.sh not present"
elif [[ ! -x "$ROOT/build/macrdnad" ]]; then
  echo "    SKIP: build/macrdnad not built (run: make macrdnad)"
else
  PFX_HELP="$(bash "$ROOT/scripts/install-prefix.sh" --help 2>&1 || true)"
  grep -q -- "--stage-existing" <<<"$PFX_HELP" || fail "install-prefix.sh does not support --stage-existing"
  STAGE_PREFIX="$TMP_ROOT/stage_prefix"
  stage_args=(--prefix "$STAGE_PREFIX" --stage-existing)
  for flag in --no-symlink --no-hip --no-radv --no-hsa --no-deps; do
    if grep -q -- "$flag" <<<"$PFX_HELP"; then stage_args+=("$flag"); fi
  done
  if grep -q -- "--bin-dir" <<<"$PFX_HELP"; then stage_args+=(--bin-dir "$TMP_ROOT/stage_bin"); fi
  if grep -q -- "--version" <<<"$PFX_HELP"; then stage_args+=(--version "0.1.0-test"); fi
  bash "$ROOT/scripts/install-prefix.sh" "${stage_args[@]}" >/dev/null ||
    fail "install-prefix.sh --stage-existing failed"

  [[ -x "$STAGE_PREFIX/libexec/macrdna/macrdnad" ]] || fail "missing staged libexec/macrdna/macrdnad"
  [[ -f "$STAGE_PREFIX/share/macrdna/VERSION" ]] || fail "missing staged share/macrdna/VERSION"
  [[ -f "$STAGE_PREFIX/share/macrdna/install.json" ]] || fail "missing staged share/macrdna/install.json"
  [[ ! -e "$STAGE_PREFIX/lib/libamdhip64.dylib" ]] || fail "--no-hip --stage-existing must not stage HIP"
  [[ ! -e "$STAGE_PREFIX/lib/libvulkan_radeon.dylib" ]] || fail "--no-radv --stage-existing must not stage RADV"
  [[ ! -e "$STAGE_PREFIX/lib/libhsa-runtime64.dylib" ]] || fail "--no-hsa --stage-existing must not stage HSA"
  for lic in LICENSE THIRD_PARTY_LICENSES.md GPL-2.0-only.txt Apache-2.0-WITH-LLVM-exception.txt Mesa-MIT.txt Mesa-LICENSE.rst NCSA-ROCm-Device-Libs.txt NCSA-ROCR-Runtime.txt mac_linuxgpu-LICENSE.txt LICENSE.amdgpu.txt; do
    [[ -s "$STAGE_PREFIX/share/macrdna/licenses/$lic" ]] || fail "missing staged license: $lic"
  done
  for hdr in wire.h metal.h metal_ring.h metal_hip.h metal_hsa.h mlg_ext.h; do
    [[ -s "$STAGE_PREFIX/include/macrdna/$hdr" ]] || fail "missing staged include/macrdna/$hdr"
  done
  for pc in macrdna-metal.pc macrdna-drm.pc; do
    [[ -s "$STAGE_PREFIX/lib/pkgconfig/$pc" ]] || fail "missing staged lib/pkgconfig/$pc"
  done
  [[ -s "$STAGE_PREFIX/lib/cmake/macrdna/macrdnaConfig.cmake" ]] || fail "missing staged macrdnaConfig.cmake"

  # Verify release archive generation (--dist-dir) produces both .sha256 and SHA256SUMS.
  DIST_OUT="$TMP_ROOT/dist_out"
  bash "$ROOT/scripts/install-prefix.sh" --dist-dir "$DIST_OUT" --version "0.1.0-test" --stage-existing --no-hip --no-radv --no-hsa --no-deps >/dev/null ||
    fail "install-prefix.sh --dist-dir failed"
  [[ -s "$DIST_OUT/macrdna-0.1.0-test-macos-arm64.tar.gz" ]] || fail "missing dist tarball"
  [[ -s "$DIST_OUT/macrdna-0.1.0-test-macos-arm64.tar.gz.sha256" ]] || fail "missing dist .sha256"
  [[ -s "$DIST_OUT/SHA256SUMS" ]] || fail "missing dist SHA256SUMS"
  (cd "$DIST_OUT" && shasum -a 256 -c SHA256SUMS >/dev/null && shasum -a 256 -c macrdna-0.1.0-test-macos-arm64.tar.gz.sha256 >/dev/null) ||
    fail "dist checksum verification failed"

  # Ad-hoc staged archive passes --verify-dir, but fails --verify-dir --require-developer-id
  SIGN_VERIFY_DIR="$TMP_ROOT/sign_verify"
  mkdir -p "$SIGN_VERIFY_DIR"
  tar -xzf "$DIST_OUT/macrdna-0.1.0-test-macos-arm64.tar.gz" -C "$SIGN_VERIFY_DIR"
  bash "$ROOT/scripts/sign-release.sh" --verify-dir "$SIGN_VERIFY_DIR/macrdna-0.1.0-test-macos-arm64" >/dev/null ||
    fail "sign-release.sh --verify-dir failed on ad-hoc staged archive"
  if bash "$ROOT/scripts/sign-release.sh" --verify-dir "$SIGN_VERIFY_DIR/macrdna-0.1.0-test-macos-arm64" --require-developer-id >/dev/null 2>&1; then
    fail "sign-release.sh --require-developer-id must reject ad-hoc signed Mach-Os"
  fi

  # Product-only hygiene: no foreign branding or build-tree paths in public SDK metadata.
  LEGACY="cin""der"
  leaks="$(grep -rIil -e "$LEGACY" "$STAGE_PREFIX/include" "$STAGE_PREFIX/lib/pkgconfig" "$STAGE_PREFIX/lib/cmake" || true)"
  [[ -z "$leaks" ]] || fail "legacy branding in staged public files: $leaks"
  path_leaks="$(grep -rIl -e "$ROOT" "$STAGE_PREFIX/include" "$STAGE_PREFIX/lib/pkgconfig" "$STAGE_PREFIX/lib/cmake" || true)"
  [[ -z "$path_leaks" ]] || fail "source-tree paths in staged public files: $path_leaks"
fi

# 9. Verify scripts/fetch-mac-linuxgpu.sh against a temporary local git repo
echo "  [9/12] testing scripts/fetch-mac-linuxgpu.sh (fresh clone, idempotent re-run, pin mismatch)"
MOCK_UPSTREAM="$TMP_ROOT/mock_mlg_upstream"
MOCK_MLG_DEST="$TMP_ROOT/mock_mlg_dest"
mkdir -p "$MOCK_UPSTREAM"
git -C "$MOCK_UPSTREAM" init -q
git -C "$MOCK_UPSTREAM" config user.email "test@example.com"
git -C "$MOCK_UPSTREAM" config user.name "Test"
printf 'all:\n\t@true\n' > "$MOCK_UPSTREAM/Makefile"
git -C "$MOCK_UPSTREAM" add Makefile
git -C "$MOCK_UPSTREAM" -c commit.gpgsign=false commit -q -m "c1"
PIN_SHA="$(git -C "$MOCK_UPSTREAM" rev-parse HEAD)"
printf '# second\n' >> "$MOCK_UPSTREAM/Makefile"
git -C "$MOCK_UPSTREAM" add Makefile
git -C "$MOCK_UPSTREAM" -c commit.gpgsign=false commit -q -m "c2"
OTHER_SHA="$(git -C "$MOCK_UPSTREAM" rev-parse HEAD)"
MLG_URL="file://$MOCK_UPSTREAM" MLG_COMMIT="$PIN_SHA" MLG_DIR="$MOCK_MLG_DEST" \
  bash "$ROOT/scripts/fetch-mac-linuxgpu.sh" >/dev/null
[[ "$(git -C "$MOCK_MLG_DEST" rev-parse HEAD)" == "$PIN_SHA" ]] || fail "fetch-mac-linuxgpu wrong commit"
[[ -f "$MOCK_MLG_DEST/Makefile" ]] || fail "fetch-mac-linuxgpu missing Makefile"
MLG_URL="file://$MOCK_UPSTREAM" MLG_COMMIT="$PIN_SHA" MLG_DIR="$MOCK_MLG_DEST" \
  bash "$ROOT/scripts/fetch-mac-linuxgpu.sh" >/dev/null
if MLG_URL="file://$MOCK_UPSTREAM" MLG_COMMIT="$OTHER_SHA" MLG_DIR="$MOCK_MLG_DEST" \
    bash "$ROOT/scripts/fetch-mac-linuxgpu.sh" >/dev/null 2>&1; then
  fail "fetch-mac-linuxgpu should reject mismatched commit pin"
fi

# 10. Makefile version validation and cold-checkout dependency graph checks
echo "  [10/12] checking Makefile version validation and cold-checkout graph"
# shellcheck disable=SC2016
for bad_tok in "" "1.0 2.0" " 1.0" "1.0 " $'\t1.0' $'1.0\t' '1.0"bad' "1.0;evil" "1.0,2" "../bad" "1.0#';id;'" $'\nSHELL=/tmp/evil' $'\n1.0' $'1.0\n' $'1.0\n2.0' '1.0$(id)' '1.0$(shell echo pwned)'; do
  if MACRDNA_VERSION="$bad_tok" make -C "$ROOT" -n macrdna >/dev/null 2>&1; then
    fail "Makefile accepted invalid env MACRDNA_VERSION='$bad_tok'"
  fi
  if MACRDNA_BUILD_ID="$bad_tok" make -C "$ROOT" -n macrdna >/dev/null 2>&1; then
    fail "Makefile accepted invalid env MACRDNA_BUILD_ID='$bad_tok'"
  fi
done
# shellcheck disable=SC2016
for bad_cli in "" "1.0 " "1.0#';id;'" $'\nSHELL=/tmp/evil' '1.0$(shell echo pwned)'; do
  if make -C "$ROOT" MACRDNA_VERSION="$bad_cli" -n macrdna >/dev/null 2>&1; then
    fail "Makefile accepted invalid CLI MACRDNA_VERSION='$bad_cli'"
  fi
done
COLD_PLAN="$(make -C "$ROOT" MLG_DIR="$TMP_ROOT/nonexistent-mlg" -n libdrm-mlg hsa build/macrdnad.o build/macrdnad_device.o build/macrdnad_hsa.o build/macrdna_gpu_host.o build/tinygpu_bridge.o 2>&1)" ||
  fail "Makefile failed cold-checkout dry-run graph resolution: $COLD_PLAN"
grep -q 'fetch-mac-linuxgpu.sh' <<<"$COLD_PLAN" || fail "cold-checkout plan missing fetch-mac-linuxgpu.sh"
grep -q 'amdgpu.c' <<<"$COLD_PLAN" || fail "cold-checkout plan missing explicit libdrm_mlg sources"

# 11. scripts/build-pkg.sh (real unsigned .pkg payload + mocked signing/notarization/stapling)
echo "  [11/12] testing scripts/build-pkg.sh (payload layout, arm64/15.0 distribution, signing & stapling)"
PKG_STUB_DIR="$TMP_ROOT/pkg_stubs"
PKG_SANDBOX="$TMP_ROOT/pkg_tmp_sandbox"
PKG_SRC="$TMP_ROOT/pkg_src/macrdna-0.1.0-macos-arm64"
PKG_ARCHIVE="$TMP_ROOT/pkg_src/macrdna-0.1.0-macos-arm64.tar.gz"
mkdir -p "$PKG_STUB_DIR" "$PKG_SANDBOX" "$PKG_SRC/bin" "$PKG_SRC/libexec/macrdna" \
  "$PKG_SRC/lib/pkgconfig" "$PKG_SRC/lib/cmake/macrdna" "$PKG_SRC/share/vulkan/icd.d"
printf '#!/bin/sh\necho "macrdna 0.1.0"\n' > "$PKG_SRC/bin/macrdna"
printf '#!/bin/sh\nexit 0\n' > "$PKG_SRC/bin/macrdna-stat"
printf '#!/bin/sh\nexit 0\n' > "$PKG_SRC/bin/macrdna-hipcc"
printf '#!/bin/sh\nexit 0\n' > "$PKG_SRC/libexec/macrdna/macrdnad"
printf 'fake-vk\n' > "$PKG_SRC/lib/libvulkan_radeon.dylib"
printf 'fake-metal\n' > "$PKG_SRC/lib/libmacrdna_metal.dylib"
# shellcheck disable=SC2016
printf 'prefix=${pcfiledir}/../..\nName: macrdna-metal\nVersion: 0.1.0\n' > "$PKG_SRC/lib/pkgconfig/macrdna-metal.pc"
printf '# fake cmake config\n' > "$PKG_SRC/lib/cmake/macrdna/macrdnaConfig.cmake"
cat > "$PKG_SRC/share/vulkan/icd.d/radeon_icd.json" <<'ICDEOF'
{
  "file_format_version": "1.0.0",
  "ICD": {
    "api_version": "1.4.340",
    "library_path": "../../../lib/libvulkan_radeon.dylib"
  }
}
ICDEOF
chmod 0755 "$PKG_SRC/bin/macrdna" "$PKG_SRC/bin/macrdna-stat" "$PKG_SRC/bin/macrdna-hipcc" "$PKG_SRC/libexec/macrdna/macrdnad"
tar -czf "$PKG_ARCHIVE" -C "$TMP_ROOT/pkg_src" "macrdna-0.1.0-macos-arm64"

# 11a. Real unsigned .pkg build + pkgutil --expand-full verification on macOS
UNSIGNED_PKG="$TMP_ROOT/macrdna-0.1.0-macos-arm64.pkg"
TMPDIR="$PKG_SANDBOX" bash "$ROOT/scripts/build-pkg.sh" \
  --archive "$PKG_ARCHIVE" \
  --version "0.1.0" \
  --output "$UNSIGNED_PKG" >/dev/null
(cd "$TMP_ROOT" && shasum -a 256 -c "$(basename "${UNSIGNED_PKG}.sha256")" >/dev/null) ||
  fail "build-pkg.sh .sha256 did not validate"
[[ -z "$(ls -A "$PKG_SANDBOX")" ]] || fail "build-pkg.sh leaked temp dir after unsigned build"

PKG_EXPAND="$TMP_ROOT/pkg_expanded"
/usr/sbin/pkgutil --expand-full "$UNSIGNED_PKG" "$PKG_EXPAND"
grep -q 'hostArchitectures="arm64"' "$PKG_EXPAND/Distribution" || fail "Distribution missing arm64 constraint"
grep -q 'min="15.0"' "$PKG_EXPAND/Distribution" || fail "Distribution missing macOS 15.0 constraint"
grep -q 'com.macrdna.pkg.core' "$PKG_EXPAND/Distribution" || fail "Distribution missing package id"
[[ -x "$PKG_EXPAND/macrdna-core-0.1.0.pkg/Payload/opt/macrdna/bin/macrdna" ]] ||
  fail "expanded .pkg missing /opt/macrdna/bin/macrdna"
[[ "$(cat "$PKG_EXPAND/macrdna-core-0.1.0.pkg/Payload/etc/paths.d/macrdna")" == "/opt/macrdna/bin" ]] ||
  fail "expanded .pkg /etc/paths.d/macrdna content mismatch"
PKG_PAYLOAD="$PKG_EXPAND/macrdna-core-0.1.0.pkg/Payload"
[[ -f "$PKG_PAYLOAD/usr/local/share/vulkan/icd.d/macrdna_radeon_icd.json" ]] ||
  fail "expanded .pkg missing /usr/local/share/vulkan/icd.d/macrdna_radeon_icd.json"
[[ -f "$PKG_PAYLOAD/usr/local/lib/pkgconfig/macrdna-metal.pc" ]] ||
  fail "expanded .pkg missing /usr/local/lib/pkgconfig/macrdna-metal.pc"
grep -q '^prefix=/opt/macrdna$' "$PKG_PAYLOAD/usr/local/lib/pkgconfig/macrdna-metal.pc" ||
  fail "expanded .pkg macrdna-metal.pc missing concrete prefix=/opt/macrdna"
[[ -L "$PKG_PAYLOAD/usr/local/lib/cmake/macrdna/macrdnaConfig.cmake" ]] ||
  fail "expanded .pkg missing /usr/local/lib/cmake/macrdna/macrdnaConfig.cmake symlink"
[[ "$(readlink "$PKG_PAYLOAD/usr/local/lib/cmake/macrdna/macrdnaConfig.cmake")" == "/opt/macrdna/lib/cmake/macrdna/macrdnaConfig.cmake" ]] ||
  fail "expanded .pkg cmake symlink target mismatch"
[[ -f "$PKG_PAYLOAD/Library/Application Support/macrdna/sdk.json" ]] ||
  fail "expanded .pkg missing /Library/Application Support/macrdna/sdk.json"
python3 - "$PKG_PAYLOAD" <<'PYEOF'
import json, pathlib, sys
p = pathlib.Path(sys.argv[1])
icd = json.loads((p / "usr/local/share/vulkan/icd.d/macrdna_radeon_icd.json").read_text())
assert icd["ICD"]["api_version"] == "1.4.340", icd
assert icd["ICD"]["library_path"] == "/opt/macrdna/lib/libvulkan_radeon.dylib", icd
sdk = json.loads((p / "Library/Application Support/macrdna/sdk.json").read_text())
assert sdk["schema_version"] == 1, sdk
assert sdk["version"] == "0.1.0", sdk
assert sdk["prefix"] == "/opt/macrdna", sdk
assert sdk["libs"]["vulkan"] == "/opt/macrdna/lib/libvulkan_radeon.dylib", sdk
assert sdk["libs"]["metal"] == "/opt/macrdna/lib/libmacrdna_metal.dylib", sdk
assert "hip" not in sdk["libs"], sdk
PYEOF
grep -q 'macrdna setup' "$PKG_EXPAND/Resources/conclusion.html" ||
  fail "conclusion.html missing macrdna setup guidance"

# 11b. Mocked signed + notarized + stapled ordering check
PKG_LOG="$TMP_ROOT/pkg_calls.log"
: > "$PKG_LOG"
cat > "$PKG_STUB_DIR/fake-pkgbuild" <<'STUBEOF'
#!/usr/bin/env bash
printf 'pkgbuild %s\n' "$*" >> "$FAKE_PKG_LOG"
out="${@: -1}"
printf 'fake-component-pkg\n' > "$out"
STUBEOF
cat > "$PKG_STUB_DIR/fake-productbuild" <<'STUBEOF'
#!/usr/bin/env bash
printf 'productbuild %s\n' "$*" >> "$FAKE_PKG_LOG"
out="${@: -1}"
printf 'fake-product-pkg\n' > "$out"
STUBEOF
cat > "$PKG_STUB_DIR/fake-pkgutil" <<'STUBEOF'
#!/usr/bin/env bash
printf 'pkgutil %s\n' "$*" >> "$FAKE_PKG_LOG"
STUBEOF
cat > "$PKG_STUB_DIR/fake-xcrun" <<'STUBEOF'
#!/usr/bin/env bash
printf 'xcrun %s\n' "$*" >> "$FAKE_PKG_LOG"
if [[ "$1" == "notarytool" && "$2" == "submit" ]]; then
  printf '{"id":"pkg-sub-456","status":"Accepted","message":"mock ok"}\n'
  exit 0
fi
if [[ "$1" == "stapler" && ( "$2" == "staple" || "$2" == "validate" ) ]]; then
  exit 0
fi
exit 1
STUBEOF
chmod +x "$PKG_STUB_DIR/fake-pkgbuild" "$PKG_STUB_DIR/fake-productbuild" \
         "$PKG_STUB_DIR/fake-pkgutil" "$PKG_STUB_DIR/fake-xcrun"

SIGNED_PKG="$TMP_ROOT/macrdna-0.1.0-signed.pkg"
TMPDIR="$PKG_SANDBOX" \
  MACRDNA_PKGBUILD_BIN="$PKG_STUB_DIR/fake-pkgbuild" \
  MACRDNA_PRODUCTBUILD_BIN="$PKG_STUB_DIR/fake-productbuild" \
  MACRDNA_PKGUTIL_BIN="$PKG_STUB_DIR/fake-pkgutil" \
  MACRDNA_XCRUN_BIN="$PKG_STUB_DIR/fake-xcrun" \
  FAKE_PKG_LOG="$PKG_LOG" \
  bash "$ROOT/scripts/build-pkg.sh" \
    --archive "$PKG_ARCHIVE" \
    --version "0.1.0" \
    --output "$SIGNED_PKG" \
    --sign-identity "Developer ID Installer: Test Signer (TEAM123456)" \
    --keychain "$FAKE_KEYCHAIN" \
    --notarize --notary-key "$FAKE_KEY" --notary-key-id "TESTKEY123" \
    --notary-issuer "00000000-0000-0000-0000-000000000000" >/dev/null
[[ -z "$(ls -A "$PKG_SANDBOX")" ]] || fail "build-pkg.sh leaked temp dir after signed build"

python3 - "$PKG_LOG" <<'PYEOF'
import sys
lines = [l.strip() for l in open(sys.argv[1], encoding="utf-8") if l.strip()]
assert len(lines) == 6, f"expected 6 calls, got {len(lines)}: {lines}"
assert lines[0].startswith("pkgbuild ") and "--identifier com.macrdna.pkg.core" in lines[0], lines[0]
assert lines[1].startswith("productbuild ") and "--sign Developer ID Installer:" in lines[1] and "--timestamp" in lines[1] and "--keychain " in lines[1], lines[1]
assert lines[2].startswith("pkgutil --check-signature "), lines[2]
assert lines[3].startswith("xcrun notarytool submit ") and "--issuer 00000000-0000-0000-0000-000000000000" in lines[3], lines[3]
assert lines[4].startswith("xcrun stapler staple "), lines[4]
assert lines[5].startswith("xcrun stapler validate "), lines[5]
PYEOF

# 11c. Reject --notarize without --sign-identity and invalid version
if bash "$ROOT/scripts/build-pkg.sh" --archive "$PKG_ARCHIVE" --version "0.1.0" --output "$TMP_ROOT/bad.pkg" --notarize --notary-profile p >/dev/null 2>&1; then
  fail "build-pkg.sh must reject --notarize without --sign-identity"
fi
if bash "$ROOT/scripts/build-pkg.sh" --archive "$PKG_ARCHIVE" --version "../evil" --output "$TMP_ROOT/bad.pkg" >/dev/null 2>&1; then
  fail "build-pkg.sh must reject invalid version"
fi
if bash "$ROOT/scripts/build-pkg.sh" --archive "$PKG_ARCHIVE" --version "0.1.0" --output "$TMP_ROOT/bad.pkg" --sign-identity "-" >/dev/null 2>&1; then
  fail "build-pkg.sh must reject ad-hoc --sign-identity '-'"
fi
if bash "$ROOT/scripts/build-pkg.sh" --archive "$PKG_ARCHIVE" --version "0.1.0" --output "$TMP_ROOT/bad.pkg" --sign-identity "Developer ID Installer: Test" --keychain "$TMP_ROOT/nonexistent.keychain-db" >/dev/null 2>&1; then
  fail "build-pkg.sh must reject nonexistent --keychain"
fi

# 11d. Offline CLI coverage for --universal, `gaming`, and universal Vulkan loader selection
echo "  [11d] testing macrdna CLI: runtime install --universal, gaming, exec vulkan loader"
if [[ -x "$ROOT/build/macrdna" ]]; then
  "$ROOT/build/macrdna" runtime install --help 2>&1 | grep -q -- "--universal" || fail "macrdna runtime install --help missing --universal"
  set +e
  universal_hip_err="$("$ROOT/build/macrdna" runtime install hip --universal 2>&1)"
  universal_hip_rc=$?
  set -e
  [[ "$universal_hip_rc" -eq 2 ]] || fail "macrdna runtime install hip --universal should exit 2 (got $universal_hip_rc)"
  grep -q -- "--universal only applies to the 'radv' runtime" <<<"$universal_hip_err" || fail "macrdna runtime install hip --universal missing clear error"
  gaming_help="$("$ROOT/build/macrdna" gaming --help 2>&1)" || fail "macrdna gaming --help should exit 0"
  for word in install bottle run; do
    grep -q -- "$word" <<<"$gaming_help" || fail "macrdna gaming --help missing '$word'"
  done
  set +e
  "$ROOT/build/macrdna" gaming bogus >/dev/null 2>&1
  gaming_bogus_rc=$?
  set -e
  [[ "$gaming_bogus_rc" -eq 2 ]] || fail "macrdna gaming bogus should exit 2 (got $gaming_bogus_rc)"
  mock_vk="$TMP_ROOT/mock_vk"
  mkdir -p "$mock_vk/apps/gaming/lib" "$mock_vk/share/vulkan/icd.d"
  : >"$mock_vk/apps/gaming/lib/libvulkan.1.dylib"
  : >"$mock_vk/share/vulkan/icd.d/radeon_icd.json"
  vk_lib="$(env -u SDL_VULKAN_LIBRARY MACRDNA_HOME="$mock_vk" "$ROOT/build/macrdna" exec vulkan -- /usr/bin/printenv SDL_VULKAN_LIBRARY)" \
    || fail "macrdna exec vulkan should succeed with a mock universal loader"
  [[ "$vk_lib" == "$mock_vk/apps/gaming/lib/libvulkan.1.dylib" ]] || fail "exec vulkan SDL_VULKAN_LIBRARY should prefer the target prefix universal loader (got '$vk_lib')"
  mock_home="$TMP_ROOT/mock_home"
  mkdir -p "$mock_home/.local/macrdna/apps/gaming/lib" "$mock_home/.local/macrdna/share/vulkan/icd.d"
  : >"$mock_home/.local/macrdna/apps/gaming/lib/libvulkan.1.dylib"
  : >"$mock_home/.local/macrdna/share/vulkan/icd.d/radeon_icd.json"
  vk_home_lib="$(env -u SDL_VULKAN_LIBRARY -u MACRDNA_HOME HOME="$mock_home" "$ROOT/build/macrdna" exec vulkan -- /usr/bin/printenv SDL_VULKAN_LIBRARY)" \
    || fail "macrdna exec vulkan should fall back to ~/.local/macrdna when MACRDNA_HOME is unset"
  [[ "$vk_home_lib" == "$mock_home/.local/macrdna/apps/gaming/lib/libvulkan.1.dylib" ]] || fail "exec vulkan SDL_VULKAN_LIBRARY should resolve ~/.local/macrdna when MACRDNA_HOME is unset (got '$vk_home_lib')"
else
  echo "    SKIP: build/macrdna not built (run: make macrdna)"
fi

# 12. Repository hygiene for the installer, packaging, and documentation files
echo "  [12/12] checking installer, packaging, and docs for stray branding or local paths"
LEGACY="cin""der"
hygiene_files=(
  "$ROOT/install.sh"
  "$ROOT/scripts/install-release.sh" "$ROOT/scripts/sign-release.sh" "$ROOT/scripts/build-pkg.sh"
  "$ROOT/scripts/render-homebrew-formula.sh" "$ROOT/scripts/macrdna-service.sh"
  "$ROOT/packaging/macos/com.macrdna.macrdnad.plist.in" "$ROOT/packaging/macos/entitlements.plist"
  "$ROOT/packaging/macos/pkg/distribution.xml.in" "$ROOT/packaging/macos/pkg/welcome.html.in" "$ROOT/packaging/macos/pkg/conclusion.html.in"
  "$ROOT/packaging/homebrew/macrdna.rb.in"
  "$ROOT/.github/workflows/ci.yml" "$ROOT/.github/workflows/release.yml"
  "$ROOT/.github/PULL_REQUEST_TEMPLATE.md"
  "$ROOT/.github/ISSUE_TEMPLATE/bug_report.yml"
  "$ROOT/.github/ISSUE_TEMPLATE/feature_request.yml"
  "$ROOT/.github/ISSUE_TEMPLATE/gpu_compatibility.yml"
  "$ROOT/.github/ISSUE_TEMPLATE/config.yml"
)
for doc in README.md CONTRIBUTING.md CODE_OF_CONDUCT.md SECURITY.md CHANGELOG.md LICENSES/THIRD_PARTY_LICENSES.md AGENTS.md CONTEXT.md \
           docs/ARCHITECTURE.md docs/CLI.md docs/SDK.md docs/HARDWARE.md docs/RECIPES.md \
           docs/adr/0001-uniform-slab-bundle-wire-v2.md \
           docs/adr/0002-amd-safe-multi-device-selection.md \
           docs/adr/0003-opt-in-recipe-isolation.md; do
  hygiene_files+=("$ROOT/$doc")
done
for f in "${hygiene_files[@]}"; do
  [[ -f "$f" ]] || fail "missing expected file: $f"
  if grep -qi -e "$LEGACY" "$f"; then fail "legacy branding found in $f"; fi
  if grep -q -e "/Users/" "$f"; then fail "local user path found in $f"; fi
done
if command -v ruby >/dev/null 2>&1; then
  for yml in "$ROOT/.github/workflows/"*.yml "$ROOT/.github/ISSUE_TEMPLATE/"*.yml; do
    [[ -f "$yml" ]] || continue
    ruby -ryaml -e 's = File.read(ARGV[0]); begin; YAML.safe_load(s, aliases: true); rescue ArgumentError; YAML.safe_load(s); end' "$yml" >/dev/null || fail "invalid YAML: $yml"
  done
fi

echo "=== ALL test_macrdna_install.sh PASSED ==="
