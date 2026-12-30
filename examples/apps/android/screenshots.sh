#!/usr/bin/env bash
# Install the debug APK on the connected emulator/device and screenshot a few examples.
# usage: ./screenshots.sh [out-dir]
set -eu
cd "$(dirname "$0")"
OUT="${1:-shots}"
PKG=com.vernallworks.wakaplayground
mkdir -p "$OUT"
adb install -r app/build/outputs/apk/debug/app-debug.apk >/dev/null
for s in hello data device sandbox web; do
  extra=""
  [ "$s" = web ] && extra="--ez allowNetwork true"
  adb shell am force-stop $PKG
  adb shell am start -n $PKG/.MainActivity -e autorun $s $extra >/dev/null
  sleep 8
  adb exec-out screencap -p > "$OUT/android-$s.png"
  echo "captured $OUT/android-$s.png"
done
