#!/usr/bin/env bash
# Run the libwaka tests on a connected Android device or emulator:
#   the C API test (tests/embed_test.c) and the Java wrapper test under the Android runtime.
# usage: tests/android_lib_run.sh <embed_test binary> <libwaka.so> <WakaTest.dex>
set -u
abs() { echo "$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"; }
EMBED=$(abs "$1"); SO=$(abs "$2"); DEX=$(abs "$3")
D=/data/local/tmp/wklib
adb shell "rm -rf $D && mkdir -p $D"
adb push "$EMBED" $D/embed_test >/dev/null
adb push "$SO" $D/libwaka.so >/dev/null
adb push "$DEX" $D/WakaTest.dex >/dev/null
adb shell "chmod 755 $D/embed_test"
rc=0
echo "== C API (embed_test)"
adb shell "cd $D && TMPDIR=$D ./embed_test; echo __exit=\$?" | tr -d '\r' | tee /tmp/embed_out.txt | tail -5
grep -q '__exit=0' /tmp/embed_out.txt || rc=1
echo "== Java wrapper (app_process)"
adb shell "cd $D && TMPDIR=$D WAKA_TEST_NETWORK=1 CLASSPATH=$D/WakaTest.dex app_process $D WakaTest $D/libwaka.so; echo __exit=\$?" | tr -d '\r' | tee /tmp/java_out.txt | tail -8
grep -q '__exit=0' /tmp/java_out.txt || rc=1
exit $rc
