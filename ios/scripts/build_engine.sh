#!/bin/zsh
# Builds what the app target links and bundles, from Xcode's pre-build phase.
#
# Simulator builds are self-contained: the engine is compiled for
# iphonesimulator with stand-ins for libslirp, the restore stack and on-device
# pairing (guest networking and installing macOS need a real device or Mac).
# Device builds use the full stack when ios/deps has been populated by
# ios/scripts/fetch_deps.sh, and otherwise fall back to the same stand-ins so
# the project still compiles and runs from a fresh clone.
set -e
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT"
unset SDKROOT IPHONEOS_DEPLOYMENT_TARGET
PLATFORM="${PLATFORM_NAME:-iphoneos}"

if [ "$PLATFORM" = "iphonesimulator" ]; then
    echo "==> [Henge] building the engine and stand-ins for iOS Simulator"
    make ios-sim-lib
else
    deps_ok=1
    for f in include/slirp/libslirp.h lib/libslirp.a lib/libglib-2.0.a lib/libintl.a lib/libpcre2-8.a lib/libhusk_rppairing.a; do
        [ -f "ios/deps/$f" ] || deps_ok=0
    done
    if [ "$deps_ok" = 1 ]; then
        echo "==> [Henge] building the full engine for iOS"
        # Remove any stand-in archives from an earlier dependency-free build:
        # build/ios comes before ios/deps/lib in the linker search paths.
        rm -f build/ios/libhengevm.a build/ios/libslirp.a build/ios/libglib-2.0.a \
              build/ios/libintl.a build/ios/libpcre2-8.a build/ios/libhusk_rppairing.a
        make ios-lib
        zsh tools/build_ios_restore.sh
    else
        echo "warning: ios/deps is incomplete; building for iOS without guest networking, the installer and built-in pairing."
        echo "warning: run ios/scripts/fetch_deps.sh for a full device build (see ios/README.md)."
        rm -f build/ios/libhengevm.a build/ios/libhengerestore.a build/ios/libhusk_rppairing.a \
              build/ios/libslirp.a build/ios/libglib-2.0.a build/ios/libintl.a build/ios/libpcre2-8.a
        make ios-lib IOS_STUBS=1
        make build/ios/libhengerestore.a build/ios/libhusk_rppairing.a IOS_STUBS=1
        # The device link line names these four libraries; empty archives keep
        # the linker happy when libslirp/glib are not present.
        printf 'static int henge_stub_placeholder;\n' > build/ios/stub.c
        xcrun --sdk iphoneos clang -target arm64-apple-ios17.0 -c build/ios/stub.c -o build/ios/stub.o
        for l in libslirp libglib-2.0 libintl libpcre2-8; do
            rm -f "build/ios/$l.a"
            xcrun ar rcs "build/ios/$l.a" build/ios/stub.o
        done
    fi
fi

make build/henge-agent.gz build/henge-touch-agent.tar.gz
if hdiutil info >/dev/null 2>&1; then
    make build/tl-samples.dmg || echo "warning: tl-samples.dmg was not built; the sample Mac apps will not be bundled."
else
    echo "note: skipping tl-samples.dmg (disk images are unavailable in this build environment)"
fi
