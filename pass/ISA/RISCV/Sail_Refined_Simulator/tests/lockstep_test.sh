#!/usr/bin/env bash
# lockstep_test.sh OUT_DIR: LIFT's `Arch_Model` against Sail's model, step by step (lift_lockstep,
# LIFTRVSail/Sail_Oracle/Lockstep.lean).
#   1. Sail/intake/fetch_runtime.sh fetches lean-sail (network on the first run); lake builds
#      lift_lockstep (the Sail model, Arch_Model, the harness);
#   2. `lift_lockstep control`: five perturbations of Arch_Model's state must each be reported;
#   3. `lift_lockstep selftest`: the directed programs, the same at every step, verdicts as expected;
#   4. `lift_lockstep random`: 100 random programs (seeds 1 to 100, 1000 body instructions each,
#      at most 2000 steps each), the same at every step;
#   5. `lift_lockstep decode`: Arch_Model's decoder against Sail's on every opcode, funct3 and funct7 and on
#      200000 random words (seed 1), with misa.M on and off.
# Prints `PASS lift_lockstep: ...` (exit 0), else one FAIL line per part that failed (exit 1).
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../../../.." && pwd)"
OUT="${1:?usage: lockstep_test.sh OUT_DIR}"
mkdir -p "$OUT"
bash "$HERE/../Sail/intake/fetch_runtime.sh" > "$OUT/fetch.log" 2>&1 \
  || { echo "FAIL lift_lockstep: fetch_runtime.sh (log $OUT/fetch.log)"; exit 1; }
(cd "$ROOT/formal/lean" && lake build lift_lockstep) > "$OUT/build.log" 2>&1 \
  || { echo "FAIL lift_lockstep: lake build lift_lockstep (log $OUT/build.log)"; exit 1; }
X="$ROOT/formal/lean/.lake/build/bin/lift_lockstep"
bad=0
part() { # <name> <pattern of the PASS line> <args...>
  local name=$1 pat=$2 rc; shift 2
  "$X" "$@" > "$OUT/$name.txt" 2>&1; rc=$?
  if [[ $rc -ne 0 ]] || ! grep -qE "$pat" "$OUT/$name.txt"; then
    echo "FAIL lift_lockstep: $name (exit $rc; $OUT/$name.txt: $(grep -m1 -E 'FAIL|DIFF|ERROR' "$OUT/$name.txt"))"
    bad=1
  else
    grep -E "$pat" "$OUT/$name.txt"
  fi
}
part control '^PASS lift_lockstep_control: ' control
part selftest '^PASS lift_lockstep_selftest: ' selftest
part random '^PASS lift_lockstep_random: ' random count:100 steps:2000 seed:1 body:1000
part decode '^PASS lift_lockstep_decode: ' decode count:200000 seed:1
[[ $bad -eq 0 ]] || exit 1
echo "PASS lift_lockstep: the control, the self-tests, 100 random programs and the decoder sweep (results in $OUT)"
