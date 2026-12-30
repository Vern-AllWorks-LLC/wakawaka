#!/usr/bin/env bash
# Build libwaka for Android apps: build/android-lib/waka-<version>.aar (+ the bare .so files).
# usage: scripts/build-android-lib.sh [version]   (needs ANDROID_NDK_HOME or NDK, and a JDK)
set -euo pipefail
cd "$(dirname "$0")/.."
VERSION="${1:-$(sed -n 's/^#define WAKA_VERSION "\(.*\)"/\1/p' src/waka.h)}"
NDK="${ANDROID_NDK_HOME:-${ANDROID_NDK_LATEST_HOME:-${NDK:-}}}"
[ -n "$NDK" ] || { echo "set ANDROID_NDK_HOME" >&2; exit 2; }
HOST=$(ls "$NDK/toolchains/llvm/prebuilt" | head -1)
TC="$NDK/toolchains/llvm/prebuilt/$HOST/bin"
API=24
OUT=build/android-lib
rm -rf "$OUT"
mkdir -p "$OUT/aar/jni" "$OUT/classes"
SRC=$(ls src/*.c | grep -v '^src/main.c$')
CFLAGS="-O2 -std=c99 -fPIC -fvisibility=hidden -DWAKA_LIBRARY -Wall -Wno-missing-field-initializers -Wno-unused-parameter -Wno-misleading-indentation"
for pair in arm64-v8a:aarch64-linux-android armeabi-v7a:armv7a-linux-androideabi x86_64:x86_64-linux-android x86:i686-linux-android; do
  abi=${pair%%:*}; triple=${pair#*:}
  mkdir -p "$OUT/aar/jni/$abi"
  # 16 KB page alignment is required on Android 15+ devices and by Google Play
  "$TC/${triple}${API}-clang" $CFLAGS -Isrc -shared -Wl,-soname,libwaka.so -Wl,-z,max-page-size=16384 \
      -o "$OUT/aar/jni/$abi/libwaka.so" $SRC bindings/android/waka_jni.c -lm -ldl -llog
  "$TC/llvm-strip" --strip-unneeded "$OUT/aar/jni/$abi/libwaka.so"
  echo "built $abi: $(wc -c < "$OUT/aar/jni/$abi/libwaka.so") bytes"
done
javac --release 8 -Xlint:-options -d "$OUT/classes" bindings/android/java/com/vernallworks/waka/*.java
(cd "$OUT/classes" && jar cf ../aar/classes.jar .)
cat > "$OUT/aar/AndroidManifest.xml" <<XML
<?xml version="1.0" encoding="utf-8"?>
<manifest xmlns:android="http://schemas.android.com/apk/res/android" package="com.vernallworks.waka">
    <uses-sdk android:minSdkVersion="$API" />
</manifest>
XML
: > "$OUT/aar/R.txt"
mkdir -p "$OUT/aar/headers" && cp src/libwaka.h "$OUT/aar/headers/"
(cd "$OUT/aar" && rm -f "../waka-$VERSION.aar" && zip -qr "../waka-$VERSION.aar" AndroidManifest.xml classes.jar R.txt jni headers)
echo "wrote $OUT/waka-$VERSION.aar"
