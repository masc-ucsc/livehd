#!/usr/bin/env bash
# csimp_gate_check.sh [DIR]: every @[csimp] theorem of the library (the modules .build-proj.sh
# built into formal/lean/.olean-dev, under every prefix of formal/lean/Futamura_Projection_Scripts/source_roots.tsv) has an
# #audit_axioms line in a built module (csimp_gate_check.lean: Lean reads the theorems from its
# csimp extension and resolves the gate lines as the gate does). First the negative control:
# fixtures/csimp_gate_check_test/CsimpGateControl.lean, built into DIR, must FAIL the check with exactly its
# four ungated theorems and its `local csimp` reported and its three gated ones not. Writes the
# logs into DIR (default generated/csimp_gate); prints `PASS csimp_gate: ...` and exits 0, or a
# FAIL line and exits 1.
set -uo pipefail
export LC_ALL=C  # the sorted name lists below
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
R="$(cd "$HERE/../../../.." && pwd)"
L="$R/formal/lean"
D="${1:-$R/generated/csimp_gate}"
FIX="$HERE/fixtures/csimp_gate_check_test"
mkdir -p "$D/olean"
fail() { echo "FAIL csimp_gate: $*"; exit 1; }

# the control: the fixture is built (its gate lines pass), then checked on its own
(cd "$L" && LEAN_PATH="$L/.olean-dev" lean -R "$FIX" -o "$D/olean/CsimpGateControl.olean" \
  "$FIX/CsimpGateControl.lean") > "$D/control_build.log" 2>&1 \
  || fail "the control fixture does not build (log $D/control_build.log)"
(cd "$L" && LEAN_PATH="$L/.olean-dev:$D/olean" lean --run "$HERE/csimp_gate_check.lean" \
  "$FIX=CsimpGateControl") > "$D/control.log" 2>&1
crc=$?
want_missing="CsimpGateControl.nativeOnly_eq CsimpGateControl.ungatedAttr_eq CsimpGateControl.ungatedScoped_eq CsimpGateControl.ungatedTwoLines_eq"
want_gated="CsimpGateControl.Inner.gatedOpenIn_eq CsimpGateControl.gatedFull_eq CsimpGateControl.gatedShort_eq"
got_missing=$(awk '$1 == "MISSING" { print $2 }' "$D/control.log" | sort | xargs)
got_gated=$(awk '$1 == "gated" { print $2 }' "$D/control.log" | sort | xargs)
got_local=$(grep -c '^LOCAL CsimpGateControl.lean:' "$D/control.log")
[[ $crc -eq 1 ]] || fail "control: the check exited $crc on the fixture, not 1 (log $D/control.log)"
[[ "$got_missing" == "$want_missing" ]] \
  || fail "control: reported missing [$got_missing], not [$want_missing] (log $D/control.log)"
[[ "$got_gated" == "$want_gated" ]] \
  || fail "control: found gated [$got_gated], not [$want_gated] (log $D/control.log)"
[[ "$got_local" == 1 ]] || fail "control: the local csimp was not reported (log $D/control.log)"
echo "control: the fixture's 4 ungated @[csimp] theorems and its local csimp reported, its 3 gated ones not"

# the library
# every source root of the repository (formal/lean/Futamura_Projection_Scripts/source_roots.tsv)
pairs=()
while IFS=$'\t' read -r p r; do
  [[ -z "$p" || "$p" == \#* ]] && continue
  pairs+=("$R/$r=$p")
done < "$L/Futamura_Projection_Scripts/source_roots.tsv"
(cd "$L" && LEAN_PATH="$L/.olean-dev" lean --run "$HERE/csimp_gate_check.lean" "${pairs[@]}") \
  > "$D/library.log" 2>&1
rc=$?
grep -vE '^gated ' "$D/library.log"
echo "(the gate line of each theorem: $D/library.log)"
[[ $rc -eq 0 ]] && grep -q '^PASS csimp_gate: ' "$D/library.log" || exit 1
