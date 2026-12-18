#!/usr/bin/env bash
# Build Henge's unsigned, ad-hoc-signed IPA on a Bitrise macOS/Xcode stack.
# SideStore or AltStore re-signs the IPA when installing it on the iPad.
set -euo pipefail
export HOMEBREW_NO_AUTO_UPDATE=1

HENGE_ROOT="${BITRISE_SOURCE_DIR:?Bitrise must set BITRISE_SOURCE_DIR}"
STIKJIT_ROOT="$(dirname "$HENGE_ROOT")/StikJIT"

missing=()
for tool in meson ninja pkg-config xcodegen cmake curl patch; do
    command -v "$tool" >/dev/null 2>&1 || missing+=("$tool")
done
if ((${#missing[@]})); then
    brew install "${missing[@]}"
fi

if ! command -v rustup >/dev/null 2>&1; then
    brew install rustup
    export PATH="$(brew --prefix rustup)/bin:$PATH"
fi
export PATH="$HOME/.cargo/bin:$PATH"
rustup default stable
rustup target add aarch64-apple-ios

cd "$HENGE_ROOT"
# libffi, glib (with pcre2 and intl), libslirp and the pairing crate are built
# straight inside Henge into ios/deps; no Husk checkout is needed.
./ios/scripts/fetch_deps.sh
for dep in libslirp.a libglib-2.0.a libintl.a libpcre2-8.a libhusk_rppairing.a; do
    test -s "$HENGE_ROOT/ios/deps/lib/$dep" || {
        echo "Missing iOS dependency: $dep" >&2
        exit 1
    }
done
test -s "$HENGE_ROOT/ios/deps/include/slirp/libslirp.h" || {
    echo "Missing iOS dependency: slirp/libslirp.h" >&2
    exit 1
}
bash ci/build-stikjit.sh "$STIKJIT_ROOT"
rm -rf "$HENGE_ROOT/ios/vendor/StikJIT"
mkdir -p "$HENGE_ROOT/ios/vendor/StikJIT"
ditto "$STIKJIT_ROOT/StikJIT.xcframework/ios-arm64/StikJIT.framework" "$HENGE_ROOT/ios/vendor/StikJIT/StikJIT.framework"
./tools/build_ios_restore.sh
make ios-lib
mkdir -p "$HOME/Desktop"
./ios/scripts/package_ipa.sh

mkdir -p "${BITRISE_DEPLOY_DIR:?Bitrise must set BITRISE_DEPLOY_DIR}"
# The IPA is intentionally ad-hoc-signed, without embedded.mobileprovision.
# Bitrise's deploy step treats an .ipa as an installable artifact and rejects it
# without a provisioning profile. Wrap it so it is uploaded as a generic file;
# users extract the IPA and let SideStore or AltStore re-sign it.
( cd "$HOME/Desktop" && zip -0 -q "$BITRISE_DEPLOY_DIR/Henge-color-fix-unsigned.zip" Henge.ipa )
