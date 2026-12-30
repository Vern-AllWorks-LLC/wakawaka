#!/usr/bin/env bash
# Build libwaka for Apple platforms (run on macOS with Xcode):
#   build/apple/CWaka.xcframework          static library for iOS devices, the iOS simulator and macOS
#   build/apple/WakaKit-<version>.zip      Swift package (WakaKit wrapper + the xcframework)
# usage: scripts/build-apple.sh [version]
set -euo pipefail
cd "$(dirname "$0")/.."
VERSION="${1:-$(sed -n 's/^#define WAKA_VERSION "\(.*\)"/\1/p' src/waka.h)}"
OUT=build/apple
rm -rf "$OUT"
mkdir -p "$OUT/headers"
SRC=$(ls src/*.c | grep -v '^src/main.c$')
CFLAGS="-O2 -std=c99 -fvisibility=hidden -DWAKA_LIBRARY -Wall -Wno-missing-field-initializers -Wno-unused-parameter -Wno-misleading-indentation"

slice() {   # sdk target name
  local sdk=$1 target=$2 name=$3 sysroot
  sysroot=$(xcrun --sdk "$sdk" --show-sdk-path)
  mkdir -p "$OUT/obj/$name"
  for f in $SRC; do
    xcrun --sdk "$sdk" clang $CFLAGS -target "$target" -isysroot "$sysroot" -Isrc -c "$f" -o "$OUT/obj/$name/$(basename "$f" .c).o"
  done
  xcrun libtool -static -no_warning_for_no_symbols -o "$OUT/obj/$name/libwaka.a" "$OUT"/obj/"$name"/*.o
  echo "built $name"
}
slice iphoneos        arm64-apple-ios13.0              ios-arm64
slice iphonesimulator arm64-apple-ios13.0-simulator    sim-arm64
slice iphonesimulator x86_64-apple-ios13.0-simulator   sim-x86_64
slice macosx          arm64-apple-macos11.0            mac-arm64
slice macosx          x86_64-apple-macos10.15          mac-x86_64

mkdir -p "$OUT/obj/sim" "$OUT/obj/mac"
lipo -create "$OUT/obj/sim-arm64/libwaka.a" "$OUT/obj/sim-x86_64/libwaka.a" -output "$OUT/obj/sim/libwaka.a"
lipo -create "$OUT/obj/mac-arm64/libwaka.a" "$OUT/obj/mac-x86_64/libwaka.a" -output "$OUT/obj/mac/libwaka.a"

cp src/libwaka.h "$OUT/headers/"
cat > "$OUT/headers/module.modulemap" <<MAP
module CWaka {
    header "libwaka.h"
    export *
}
MAP
xcodebuild -create-xcframework \
  -library "$OUT/obj/ios-arm64/libwaka.a" -headers "$OUT/headers" \
  -library "$OUT/obj/sim/libwaka.a" -headers "$OUT/headers" \
  -library "$OUT/obj/mac/libwaka.a" -headers "$OUT/headers" \
  -output "$OUT/CWaka.xcframework"

# Swift package with the framework inside: unzip and add it to Xcode as a local package
PKG="$OUT/WakaKit"
mkdir -p "$PKG"
cp -R bindings/swift/Package.swift bindings/swift/Sources bindings/swift/Tests bindings/swift/README.md "$PKG/"
cp -R "$OUT/CWaka.xcframework" "$PKG/"
(cd "$OUT" && ditto -c -k --sequesterRsrc --keepParent CWaka.xcframework "waka-$VERSION-apple.xcframework.zip" \
           && ditto -c -k --sequesterRsrc --keepParent WakaKit "WakaKit-$VERSION.zip")
echo "wrote $OUT/waka-$VERSION-apple.xcframework.zip and $OUT/WakaKit-$VERSION.zip"
