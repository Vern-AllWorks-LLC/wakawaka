#!/usr/bin/env bash
# Run the test suite on a connected Android device or emulator through adb.
# usage: tests/android_run.sh path/to/waka-android-binary
set -u
BIN="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
D=/data/local/tmp/wk
cd "$(dirname "$0")"
adb shell "rm -rf $D && mkdir -p $D/cases"
adb push "$BIN" $D/waka >/dev/null
adb push cases/. $D/cases/ >/dev/null
adb push ../examples/hello.wk $D/ >/dev/null
adb shell "chmod 755 $D/waka"
pass=0; fail=0
run() { adb shell "cd $D && TMPDIR=$D NO_COLOR=1 ./waka $* 2>&1; echo __exit=\$?" | tr -d '\r'; }
for t in cases/*.wk; do
  exp="${t%.wk}.out"; [ -f "$exp" ] || continue
  raw="$(run run "$t")"
  code="$(printf '%s\n' "$raw" | sed -n 's/^__exit=//p' | tail -1)"
  out="$(printf '%s\n' "$raw" | sed '/^__exit=/d')"
  case "$(basename "$t")" in err_*) out="$out
exit=$code" ;; esac
  if [ "$out" == "$(tr -d '\r' < "$exp")" ]; then pass=$((pass+1)); else fail=$((fail+1)); echo "FAIL: $t"; diff <(printf '%s\n' "$out") "$exp" | head -15; fi
done
check() { if printf '%s' "$2" | grep -q "$3"; then pass=$((pass+1)); else fail=$((fail+1)); echo "FAIL: $1"; printf '%s\n' "$2" | head -10; fi; }
check version "$(run version)" "WakaWaka .* (linux"
check shell "$(run eval "'\$\`echo from-android-shell\`.trim()'")" "from-android-shell"
check tempdir "$(run eval "'os.tempDir()'")" "$D"
check build "$(adb shell "cd $D && ./waka build hello.wk -o hello_native && ./hello_native" | tr -d '\r')" "Hello, World!"
check json "$(run eval --json "'[1, 2, 3].map(|n| n * n)'")" '"value":"\[1, 4, 9\]"'
check sandbox "$(run run --json --sandbox -e "'\$\`id\`'")" '"kind":"permission"'
mcp_out="$(printf '%s\n' '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"waka_run","arguments":{"code":"println(6 * 7)"}}}' > /tmp/mcp_req.jsonl; adb push /tmp/mcp_req.jsonl $D/ >/dev/null; adb shell "cd $D && TMPDIR=$D ./waka mcp < mcp_req.jsonl" | tr -d '\r')"
check mcp "$mcp_out" "42"
echo "android passed: $pass, failed: $fail"
[ "$fail" -eq 0 ]
