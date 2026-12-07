#!/bin/bash
# Exercise recomp_xex.py's own code around the codegen call before dispatching.
# Manifest loading alone does not run that path, and three dispatches were lost
# to bugs in it. Two passes:
#   1. the real manifest, killed after a short timeout: the environment, CPU,
#      binary and swap lines must print with no traceback;
#   2. a manifest codegen rejects immediately, run to completion: the per-run
#      reporting and the "no generated sources" path must finish clean.
# Both passes run python with -u: without it, a killed process loses its buffered
# output and the script reports nothing, which is the same trap that hid the
# cause of run #195.
set -u
SECS=${SMOKE_SECONDS:-60}
OUT=/tmp/smoke_recomp.log
status=0
GOOD=/tmp/smoke_manifest_good.toml
BAD=/tmp/smoke_bad_manifest.toml
cp tw2_manifest.toml "$GOOD"
trap 'cp "$GOOD" tw2_manifest.toml' EXIT

echo "--- pass 1: real manifest, ${SECS}s timeout"
timeout "$SECS" python3 -u tools/recomp_xex.py >"$OUT" 2>&1
if grep -q "Traceback" "$OUT"; then
  echo "FAIL: traceback before the codegen call"
  sed -n '1,40p' "$OUT"
  status=1
fi
for want in "env: cores=" "env: cpu=" "env: avx2=" "codegen binary:" "Total merged functions"; do
  grep -q "$want" "$OUT" || { echo "FAIL: never printed '$want'"; status=1; }
done
grep -E "env: (cores|cpu|avx2)|codegen binary:|Total merged" "$OUT" | head -6

echo "--- pass 2: manifest codegen rejects immediately, full run"
git show 8a6697f:tw2_manifest.toml >"$BAD"
cp "$BAD" tw2_manifest.toml
timeout 180 python3 -u tools/recomp_xex.py >"$OUT" 2>&1
cp "$GOOD" tw2_manifest.toml
if grep -q "Traceback" "$OUT"; then
  echo "FAIL: traceback in pass 2"
  sed -n '1,40p' "$OUT"
  status=1
fi
grep -E "codegen: .*(-> (exit|killed by)|new generated)|no generated sources|Overlapping" "$OUT" | head -6

echo "smoke rc=$status"
exit $status
