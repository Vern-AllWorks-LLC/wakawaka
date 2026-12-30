#!/usr/bin/env bash
# Runs every tests/cases/*.wk and compares stdout+stderr (and the exit code for err_*) with the .out file.
# usage: tests/run_tests.sh [path/to/waka]
set -u
WAKA="${1:-$(dirname "$0")/../waka}"
case "$WAKA" in /*|[A-Za-z]:*) ;; *) WAKA="$(cd "$(dirname "$WAKA")" && pwd)/$(basename "$WAKA")" ;; esac
cd "$(dirname "$0")"
export NO_COLOR=1
pass=0; fail=0
for t in cases/*.wk; do
  exp="${t%.wk}.out"
  [ -f "$exp" ] || continue
  out="$("$WAKA" run "$t" 2>&1)"; code=$?
  case "$(basename "$t")" in err_*) out="$out
exit=$code" ;; esac
  if [ "$(printf '%s' "$out" | tr -d '\r')" == "$(tr -d '\r' < "$exp")" ]; then
    pass=$((pass+1))
  else
    fail=$((fail+1)); echo "FAIL: $t"
    diff <(printf '%s\n' "$out" | tr -d '\r') <(tr -d '\r' < "$exp") | head -20
  fi
done
# waka check golden files
for t in cases/*.check; do
  src="${t%.check}.wk"
  out="$("$WAKA" check "$src" 2>&1)"
  if [ "$(printf '%s' "$out" | tr -d '\r')" == "$(tr -d '\r' < "$t")" ]; then pass=$((pass+1)); else fail=$((fail+1)); echo "FAIL: check $src"; diff <(printf '%s\n' "$out") "$t" | head -20; fi
done
# formatter: idempotent and the formatted program still parses, on every example
for f in ../examples/*.wk ../bootstrap/*.wk cases/*.wk; do
  case "$(basename "$f")" in err_syntax.wk) continue ;; esac
  a="$("$WAKA" fmt --stdout "$f" 2>&1)" || { fail=$((fail+1)); echo "FAIL: fmt $f"; echo "$a" | head -5; continue; }
  b="$(printf '%s\n' "$a" | "$WAKA" fmt --stdout - 2>&1)"
  if [ "$a" == "$b" ]; then pass=$((pass+1)); else fail=$((fail+1)); echo "FAIL: fmt not idempotent $f"; diff <(echo "$a") <(echo "$b") | head -10; fi
done
echo "passed: $pass, failed: $fail"
[ "$fail" -eq 0 ]
