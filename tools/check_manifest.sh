#!/bin/bash
# Gate a codegen dispatch on the real pinned rexglue binary loading the manifest.
# The CI job fails at manifest load before any disassembly (0.0s), so a local
# load check catches the same class of error without spending a run.
# Requires: zero "Overlapping boundaries" lines, zero config errors, and a
# successful function-map load. Full codegen is NOT run; the load stage is.
set -u
REX=${REXGLUE:-./upstream/rexglue-sdk/out/linux-amd64/rexglue}
MAN=${1:-tw2_manifest.toml}
LOG=/tmp/check_manifest.log

ver=$("$REX" --version 2>&1 | tail -1 | tr -d '[:space:]')
if [ "$ver" != "0.10.0" ]; then
  echo "FAIL: rexglue is '$ver', the pinned version is 0.10.0"
  exit 1
fi

timeout "${LOAD_TIMEOUT:-60}" "$REX" --log-level debug codegen "$MAN" >"$LOG" 2>&1
rc=$?
if [ $rc -ne 0 ] && [ $rc -ne 124 ]; then
  echo "NOTE: codegen exited $rc before the load timeout; reading the log anyway"
fi

bad=$(grep -nE "Overlapping boundaries|Failed to load manifest|Invalid function|\[config\].*(error|invalid|unknown)|overlaps" "$LOG")
if [ -n "$bad" ]; then
  echo "FAIL: manifest rejected by rexglue 0.10.0"
  echo "$bad"
  exit 1
fi

if ! grep -q "\[functions\] added/updated" "$LOG"; then
  echo "FAIL: the function map never loaded (no [functions] line)"
  sed -n '1,20p' "$LOG"
  exit 1
fi

# A load that stops before the Register phase is the crash shape of #195 (the
# binary died 0.2s in with no output at all), so require the phase line too.
if ! grep -q "phase .*Register" "$LOG"; then
  echo "FAIL: never reached the Register phase"
  tail -20 "$LOG"
  exit 1
fi

echo "OK: $(grep -m1 '\[functions\] added/updated' "$LOG" | sed 's/^.*\[functions\]/[functions]/'), reached the Register phase"
grep -E "^\[config\].*warn" "$LOG" | head -5
exit 0
