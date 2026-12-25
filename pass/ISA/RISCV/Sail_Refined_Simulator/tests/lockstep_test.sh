#!/usr/bin/env bash
# lockstep_test.sh OUT_DIR: LIFT's `RV32_Arch_Model` against Sail's model, step by step (lift_lockstep,
# LIFTRV32Sail/Sail_Oracle/Lockstep.lean).
#   1. Sail/intake/fetch_runtime.sh fetches lean-sail (network on the first run); lake builds
#      lift_lockstep (the Sail model, RV32_Arch_Model, the harness);
#   2. `lift_lockstep control`: five perturbations of RV32_Arch_Model's state must each be reported;
#   3. `lift_lockstep selftest`: the directed programs, the same at every step, verdicts as expected;
#   4. `lift_lockstep random`: 100 random programs (seeds 1 to 100, 1000 body instructions each,
#      at most 2000 steps each), the same at every step;
#   5. `lift_lockstep decode`: RV32_Arch_Model's decoder against Sail's on every opcode, funct3 and funct7 and on
#      200000 random words (seed 1), with misa.M on and off;
#   6. `lift_lockstep image`: a raw program (addi, addi, sw, lw, ebreak) at address 0 on a platform given on
#      the command line, RAM the whole 32-bit space, reset 0, misa RV32I (Sail_Oracle.startSeqOn,
#      RV32_Arch_Model.initOn), the same at each of its 5 steps up to the ebreak's trap; and the same bytes at
#      0x80000000 on the configuration's platform, where the store faults at step 3.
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
printf '\x93\x00\x50\x00\x13\x81\x70\x00\x23\x20\x20\x02\x83\x21\x00\x02\x73\x00\x10\x00' > "$OUT/image.bin"
part image0 '^lift_lockstep image: 1 programs, 1 the same at every step, 0 different; 5 steps' image "$OUT/image.bin" \
  base:0 plat:0,0x100000000,0x100001000,0x1000,0x102000000,0xC0000 reset:0 misa:0x40000100 stop:trap
part imagelift '^lift_lockstep image: 1 programs, 1 the same at every step, 0 different; 3 steps' image "$OUT/image.bin" stop:trap
[[ $bad -eq 0 ]] || exit 1
echo "PASS lift_lockstep: the control, the self-tests, 100 random programs, the decoder sweep and a raw image on two platforms (results in $OUT)"
