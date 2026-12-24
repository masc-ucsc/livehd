#!/usr/bin/env bash
# lockstep_riscv_tests.sh OUT_DIR: lift_lockstep (RV32_Arch_Model against Sail, step by step) on every riscv-tests
# program of oracle_riscv_tests.tsv ($RISCV_TESTS/<test>, riscv-tests' build/isa). Needs
# formal/lean/.lake/build/bin/lift_lockstep (lockstep_test.sh builds it).
#
# Each program must run the same on both models to its end, with the verdict, steps and minstret of
# oracle_riscv_tests.tsv, rv32uc-p-rvc and rv32mi-p-ma_fetch (which run compressed instructions)
# included since milestone M4's C slice (before, RV32_Arch_Model stopped UNSUPPORTED at their first one).
# Prints `PASS lockstep_riscv_tests: ...` (exit 0) or one `FAIL ...` line per difference (exit 1).
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../../../.." && pwd)"
OUT="${1:?usage: lockstep_riscv_tests.sh OUT_DIR}"
X="$ROOT/formal/lean/.lake/build/bin/lift_lockstep"
T="${RISCV_TESTS:?RISCV_TESTS (riscv-tests build/isa) is not set}"
[[ -x "$X" ]] || { echo "FAIL lockstep_riscv_tests: no $X (run lockstep_test.sh first)"; exit 1; }
mkdir -p "$OUT"
: > "$OUT/runs.txt"
n=0; bad=0; nsame=0
while IFS=$'\t' read -r test verdict steps minstret; do
  [[ -z "$test" || "$test" == \#* ]] && continue
  n=$((n + 1))
  if [[ ! -f "$T/$test" ]]; then echo "FAIL lockstep_riscv_tests: no $T/$test"; bad=$((bad + 1)); continue; fi
  "$X" "$T/$test" > "$OUT/$test.txt" 2>&1
  line=$(head -1 "$OUT/$test.txt")
  echo "$line" >> "$OUT/runs.txt"
  if [[ "$line" == "$test SAME steps=$steps verdict=$verdict minstret=$minstret" ]]; then
    nsame=$((nsame + 1))
  else
    echo "FAIL lockstep_riscv_tests: $test: '$line', expected SAME steps=$steps verdict=$verdict minstret=$minstret"
    sed -n '2,12p' "$OUT/$test.txt"
    bad=$((bad + 1))
  fi
done < "$HERE/oracle_riscv_tests.tsv"
[[ $n -gt 0 && $bad -eq 0 ]] || { [[ $n -gt 0 ]] || echo "FAIL lockstep_riscv_tests: no test listed"; exit 1; }
echo "PASS lockstep_riscv_tests: $n tests: $nsame the same to the end (verdict, steps and minstret as in the table; rv32uc-p-rvc and rv32mi-p-ma_fetch run compressed instructions)"
