#!/usr/bin/env bash
#
# mayhem/test.sh — RUN the known-answer USB enumeration test built by mayhem/build.sh
# (mayhem/harnesses/test_usbd.c: descriptors, SET_ADDRESS/SET_CONFIG, CDC line coding, loopback,
# stalls). Upstream ships no tests of its own. Counts come from the test's "ok/not ok" lines; a run
# that prints no SUMMARY line (crash, no-op) counts as a failure.
set -uo pipefail
[ -n "${SOURCE_DATE_EPOCH:-}" ] || unset SOURCE_DATE_EPOCH
: "${SRC:=/mayhem}"
cd "$SRC"

emit_ctrf() {
  local tool="$1" passed="$2" failed="$3" skipped="${4:-0}" pending="${5:-0}" other="${6:-0}"
  local tests=$(( passed + failed + skipped + pending + other ))
  cat > "${CTRF_REPORT:-$SRC/ctrf-report.json}" <<JSON
{
  "results": {
    "tool": { "name": "$tool" },
    "summary": {
      "tests": $tests,
      "passed": $passed,
      "failed": $failed,
      "pending": $pending,
      "skipped": $skipped,
      "other": $other
    }
  }
}
JSON
  printf 'CTRF {"results":{"tool":{"name":"%s"},"summary":{"tests":%d,"passed":%d,"failed":%d,"pending":%d,"skipped":%d,"other":%d}}}\n' \
    "$tool" "$tests" "$passed" "$failed" "$pending" "$skipped" "$other"
  [ "$failed" -eq 0 ]
}

T="$SRC/mayhem/build/test_usbd"
if [ ! -x "$T" ]; then
  echo "test.sh: $T missing — mayhem/build.sh did not build it" >&2
  emit_ctrf "tap" 0 1
  exit 1
fi

out="$("$T" 2>&1)"; rc=$?
printf '%s\n' "$out"
passed=$(printf '%s\n' "$out" | grep -c '^ok ' || true)
failed=$(printf '%s\n' "$out" | grep -c '^not ok ' || true)
if ! printf '%s\n' "$out" | grep -qx "SUMMARY passed=$passed failed=$failed"; then
  echo "test.sh: missing or inconsistent SUMMARY line (rc=$rc)" >&2
  failed=$(( failed + 1 ))
fi
[ "$rc" -eq 0 ] || [ "$failed" -gt 0 ] || failed=1
emit_ctrf "tap" "$passed" "$failed"
