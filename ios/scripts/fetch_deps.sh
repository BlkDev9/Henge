#!/bin/zsh
# Copies the prebuilt iOS pieces Henge links into ios/deps (not in git):
#   libhusk_rppairing.a   on-device pairing (Husk's src/rppairing-ios, scripts/build_rppairing_ios.sh)
#   libslirp, glib, intl, pcre2 (arm64 iOS static libraries, Husk's scripts/build_ios.sh)
#   libslirp's headers, so the engine builds without pointing IOS_DEPS at Husk
# StikJIT lives in ios/vendor/StikJIT and needs no checkout. A clone builds and
# runs without ios/deps (without guest networking, the installer and built-in
# pairing); this is only for a complete device build.
set -e
HUSK=${HUSK:-$HOME/Documents/Coding/Husk}
DEPS="$(cd "$(dirname "$0")/.." && pwd)/deps"
if [ ! -d "$HUSK" ]; then
    echo "Husk not found at $HUSK (set HUSK to a built checkout; see ios/README.md)" >&2
    exit 1
fi
mkdir -p "$DEPS/lib" "$DEPS/include/slirp"
cp "$HUSK/build/ios-arm64/lib/libhusk_rppairing.a" "$DEPS/lib/"
for l in libslirp libglib-2.0 libintl libpcre2-8; do
    cp "$HUSK/build/ios-arm64/sysroot/lib/$l.a" "$DEPS/lib/"
done
cp "$HUSK"/build/ios-arm64/sysroot/include/slirp/*.h "$DEPS/include/slirp/"
echo "deps in $DEPS"
