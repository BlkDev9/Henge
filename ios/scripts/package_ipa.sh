#!/bin/zsh
# Builds Henge for iOS and writes ~/Desktop/Henge.ipa (or ~/Desktop/Henge.tipa with --trollstore).
# Unsigned build, then signed ad hoc inside out with the entitlements file named by the
# HENGE_ENTITLEMENTS environment variable (default Henge/Henge.entitlements), as Husk's
# package_ipa.sh does: the sideloader (SideStore, AltStore, Impactor) re-signs it
# with the user's own certificate and keeps the entitlements it can.
# --trollstore strips the entitlements TrollStore bans under PPL/TXM.
set -e
IOS="$(cd "$(dirname "$0")/.." && pwd)"
TROLLSTORE=false
[ "$1" = "--trollstore" ] && TROLLSTORE=true
OUT="${HENGE_IPA_OUT:-$HOME/Desktop/Henge.ipa}" # HENGE_IPA_OUT: somewhere else (a trial build that must not replace the one on the Desktop)
[ "$TROLLSTORE" = true ] && OUT="$HOME/Desktop/Henge.tipa"
mkdir -p "$(dirname "$OUT")"
# The full device build needs the prebuilt iOS libraries, built into ios/deps
# (not in git) by fetch_deps.sh from their upstream sources. A fresh clone
# builds with stand-ins for them, but an IPA has to carry the real networking,
# installer and pairing pieces.
need_deps() {
    for f in include/slirp/libslirp.h lib/libslirp.a lib/libglib-2.0.a lib/libintl.a lib/libpcre2-8.a lib/libhusk_rppairing.a; do
        [ -f "$IOS/deps/$f" ] || return 1
    done
    return 0
}
need_deps || "$IOS/scripts/fetch_deps.sh"
if ! need_deps; then
    echo "==> ios/deps is incomplete; refusing to package without the full iOS dependencies" >&2
    exit 1
fi
# A merge that kept both sides of a function, a case label or a property fails the build below at the
# first copy, after everything before it has compiled. This lists every one of them in a second. It
# exits non-zero, and set -e stops here: nothing is packaged from a tree that cannot compile.
python3 "$IOS/../tools/check_merge_duplicates.py"
cd "$IOS"
# Which code and which Xcode produced the log below: a failure is only worth chasing on the build you meant to make.
echo "==> building $(git -C "$IOS/.." rev-parse --short=12 HEAD 2>/dev/null || echo unknown) with $(xcodebuild -version | head -1)"
xcodegen generate >/dev/null
DD="$IOS/build/DerivedData"
mkdir -p "$IOS/build"
xcodebuild -project Henge.xcodeproj -scheme Henge -configuration Release -sdk iphoneos -destination 'generic/platform=iOS' \
    -derivedDataPath "$DD" CODE_SIGNING_ALLOWED=NO CODE_SIGNING_REQUIRED=NO CODE_SIGN_IDENTITY="" build > "$DD.buildlog" 2>&1 || {
    # Never package what an older build left behind.
    grep -E "error:|FAILED:|\*\* BUILD|Error [0-9]" "$DD.buildlog" | sort -u
    # Which file included a missing header, and which step failed: the lines above each error say that,
    # the error line alone does not.
    grep -E -B4 "fatal error:|error:" "$DD.buildlog" | head -120
    # And the tool invocation itself: xcodebuild logs it as one very long line some way above the
    # diagnostic, out of reach of the four lines above, and its --sdk/-target/-isysroot say which SDK
    # compiled the file.
    n=$(grep -n -m1 -E "fatal error:|error:" "$DD.buildlog" | cut -d: -f1)
    if [ -n "$n" ]; then sed -n "$(( n > 40 ? n - 40 : 1 )),$(( n + 1 ))p" "$DD.buildlog"; fi
    # A run script that fails without an "error:" of its own (hdiutil, a make target, a cp) matches neither grep
    # above, and the summary is then only "** BUILD FAILED **" plus the make line: the log's tail has the command
    # that failed and what it said.
    if [ -z "$n" ]; then tail -80 "$DD.buildlog"; fi
    echo "==> the build failed; nothing packaged" >&2
    exit 1
}
grep -E "BUILD" "$DD.buildlog" || true
APP="$DD/Build/Products/Release-iphoneos/Henge.app"
rc=0
for f in "$APP/Henge" "$APP/henge-jit.js" "$APP/PlugIns/HengeJITHelper.appex/HengeJITHelper" \
         "$APP/Frameworks/StikJIT.framework/StikJIT" "$APP/Frameworks/StikJIT.framework/Info.plist"; do
    if [ -f "$f" ]; then printf "  ok       %s\n" "${f#$APP/}"; else echo "  MISSING  ${f#$APP/}" >&2; rc=1; fi
done
[ $rc -eq 0 ] || { echo "==> bundle is not installable; refusing to package" >&2; exit 1; }

STAGE="$(mktemp -d "$DD/stage.XXXXXX")"
trap 'rm -rf "$STAGE"' EXIT
mkdir -p "$STAGE/Payload"
cp -R "$APP" "$STAGE/Payload/"
ENT="$STAGE/entitlements.plist"
# HENGE_ENTITLEMENTS picks another file, as for xcodebuild (Henge/Henge.personal.entitlements for a free team).
cp "$IOS/${HENGE_ENTITLEMENTS:-Henge/Henge.entitlements}" "$ENT"
BANNED_KEYS=("com.apple.private.cs.debugger" "dynamic-codesigning" "com.apple.private.skip-library-validation")
if [ "$TROLLSTORE" = true ]; then for k in "${BANNED_KEYS[@]}"; do plutil -remove "$k" "$ENT" 2>/dev/null || true; done; fi
SAPP="$STAGE/Payload/Henge.app"
plutil -insert HengeBuildCommit -string "$(git -C "$IOS/.." rev-parse --short=12 HEAD 2>/dev/null || echo unknown)" "$SAPP/Info.plist"
plutil -insert HengeBuildDate -string "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$SAPP/Info.plist"
# Apple's boot ROM is fetched on the device (BootROM.swift) and must never ship. An older build folder can still
# hold a copy from when the app bundled it, so it goes, and nothing is packaged if any is left.
rm -f "$SAPP/AVPBooter.vmapple2.bin"
if [ -n "$(find "$STAGE" -iname 'AVPBooter*' -o -iname 'AVPSEPBooter*')" ]; then
  echo "Apple's boot ROM is in the app: not packaging." >&2
  exit 1
fi
sign() { codesign --force --sign - --timestamp=none "$@"; }
for fw in "$SAPP"/Frameworks/*.framework; do [ -d "$fw" ] && sign "$fw"; done
for ex in "$SAPP"/PlugIns/*.appex; do [ -d "$ex" ] && sign "$ex"; done
sign --entitlements "$ENT" "$SAPP"
EMBEDDED=$(codesign -d --entitlements - "$SAPP" 2>&1 || true)
# Every key the entitlements file asks for must be in the signature.
for k in $(plutil -convert json -o - "$ENT" | python3 -I -c 'import json, sys; print(" ".join(json.load(sys.stdin)))'); do
    grep -q "$k" <<< "$EMBEDDED" || { echo "==> $k did not embed; refusing to package" >&2; exit 1; }
done
( cd "$STAGE" && zip -qry "$STAGE/package.tmp" Payload )
mv -f "$STAGE/package.tmp" "$OUT" # atomic: a half-written IPA never sits where the good one was
echo "==> $OUT ($(du -h "$OUT" | cut -f1))"
