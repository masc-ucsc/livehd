#!/usr/bin/env bash
# isem_test.sh OUT_DIR: the ISem terms of RV32I, M and the CSR and system instructions (milestone G1,
# widened in M4; read off Sail's own execute since G5a) against RV32_Arch_Model's hand-written bodies, as
# compiled code.
#   1. build-opt.sh builds the native isem_random (NO_DEFAULT_ROOTS=1: only its own modules, among
#      them LIFTRV32Sail/ISemTerms.lean, the generated terms, and RV32_Arch_Model/Exec.lean, the cross-check's
#      proofs) into NATROOT (default OUT_DIR/natroot); check_fresh.sh checks it is a build of the current
#      sources;
#   2. `isem_random trials:500 seed:1`: each of the 62 rows of archTable on 500 random machines and
#      fields, RV32_Arch_Model.execute_hand (M2.1's bodies) against the row's term (archRun), and against the
#      term semOf finds; every
#      run the same; the control (six wrong pairs: SLT/SLTU, ADD/SUB, BEQ/BNE, LW/LH, CSRRS/CSRRC,
#      MRET/SRET) caught; and the 28 rows that can end otherwise than retiring did on some state (the
#      jumps, branches, loads and stores trap; the CSR instructions, MRET, SRET, WFI and ILLEGAL can be
#      illegal; ECALL and EBREAK trap; WFI waits);
#   3. the proof's control, on formal/lean/.olean-dev (.build-proj.sh): the reifier's proof step
#      (`isem_prove`) closes SLT against its own term, and fails on SLT against SLTU's term.
# The theorem execute_hand_eq_isem already proves the equality; this checks the executable path. The
# terms are a generated file; the bridge's lake build checks it against the reading of Sail.
# Prints `PASS isem_test: ...` (exit 0), else a FAIL line (exit 1).
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../../../.." && pwd)"
SR="$(cd "$HERE/.." && pwd)"
L="$ROOT/formal/lean"
OUT="${1:?usage: isem_test.sh OUT_DIR}"
NATROOT="${NATROOT:-$OUT/natroot}"
mkdir -p "$OUT"
(cd "$L" && NO_DEFAULT_ROOTS=1 ROOT="$NATROOT" bash Futamura_Projection_Scripts/build-opt.sh \
  "$SR/tests/isem_random.lean") > "$OUT/build.log" 2>&1 \
  || { echo "FAIL isem_test: build-opt.sh (log $OUT/build.log)"; exit 1; }
bash "$ROOT/pass/lean/tools/tests/check_fresh.sh" "$ROOT" "$NATROOT/nat" isem_random \
  || { echo "FAIL isem_test: the native is not a build of the current sources"; exit 1; }
"$NATROOT/nat/isem_random" trials:500 seed:1 > "$OUT/random.txt" 2>&1
rc=$?
line=$(grep -m1 -E '^(PASS|FAIL) isem_random: ' "$OUT/random.txt")
if [[ $rc -ne 0 || "$line" != PASS* ]]; then
  echo "FAIL isem_test: isem_random (exit $rc; $OUT/random.txt: $(grep -m1 -E 'DIFF|MISSED|FAIL' "$OUT/random.txt"))"
  exit 1
fi
traps=$(sed -n 's/.* rows_with_traps=\([0-9]*\) .*/\1/p' <<< "$line")
if [[ "$traps" != 28 ]]; then
  echo "FAIL isem_test: $traps rows ended otherwise than retiring on some state, expected 28 (the jumps, branches, loads, stores, CSR instructions, ECALL, EBREAK, MRET, SRET, WFI, ILLEGAL): $line"
  exit 1
fi
# 3. the proof's control
bash "$ROOT/pass/lean/tools/tests/check_fresh.sh" "$ROOT" \
  || { echo "FAIL isem_test: formal/lean/.olean-dev is not a build of the current sources"; exit 1; }
control() { # <file> <term>
  cat > "$OUT/$1.lean" <<EOF
import LIFTRV32Sail.ISemTerms
import LIFTRV32Sail.ISemIface
open LIFTRV32Sail.RV32_Arch_Model LIFTRV32Sail.ISem LIFT.ISem
example (rs2 rs1 rd : BitVec 5) (m : Machine) :
    execute_hand m (.RTYPE rs2 rs1 rd .SLT) = archRun $2 (.cons rs2 (.cons rs1 (.cons rd .nil))) m := by
  isem_prove archReify [$2]
EOF
  (cd "$L" && LEAN_PATH="$L/.olean-dev" lean "$OUT/$1.lean") > "$OUT/$1.txt" 2>&1
}
control control_right sem_SLT \
  || { echo "FAIL isem_test: isem_prove did not prove SLT against its own term ($OUT/control_right.txt)"; exit 1; }
if control control_wrong sem_SLTU || ! grep -q 'the proof did not close' "$OUT/control_wrong.txt"; then
  echo "FAIL isem_test: isem_prove did not refuse SLT against SLTU's term ($OUT/control_wrong.txt)"
  exit 1
fi
echo "PASS isem_test: ${line#PASS isem_random: } proof_control=refused"
