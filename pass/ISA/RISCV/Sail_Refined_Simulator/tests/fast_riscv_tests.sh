#!/usr/bin/env bash
# fast_riscv_tests.sh OUT_DIR: LIFT's simulator on every riscv-tests program of oracle_riscv_tests.tsv
# ($RISCV_TESTS/<test>, riscv-tests' build/isa).
#   1. `lift_run <test>`: the verdict, steps and minstret of oracle_riscv_tests.tsv (those of Sail's
#      model), on every test; rv32uc-p-rvc and rv32mi-p-ma_fetch run compressed instructions, which
#      RV32_Arch_Model and Fast_Engine run since milestone M4's C slice (before, they stopped UNSUPPORTED there);
#   2. `fast_lockstep <test>`: Fast_Engine and RV32_Arch_Model the same at every step, to the end.
# Needs NATROOT/nat/{lift_run,fast_lockstep} (NATROOT default OUT_DIR/natroot; fast_lockstep_test.sh
# builds them). Prints `PASS fast_riscv_tests: ...` (exit 0) or one `FAIL ...` line per difference.
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../../../.." && pwd)"
OUT="${1:?usage: fast_riscv_tests.sh OUT_DIR}"
NATROOT="${NATROOT:-$OUT/natroot}"
T="${RISCV_TESTS:?RISCV_TESTS (riscv-tests build/isa) is not set}"
X="$NATROOT/nat/lift_run"; Y="$NATROOT/nat/fast_lockstep"
for b in lift_run fast_lockstep; do
  [[ -x "$NATROOT/nat/$b" ]] || { echo "FAIL fast_riscv_tests: no $NATROOT/nat/$b (run fast_lockstep_test.sh first)"; exit 1; }
done
bash "$ROOT/pass/lean/tools/tests/check_fresh.sh" "$ROOT" "$NATROOT/nat" lift_run fast_lockstep \
  || { echo "FAIL fast_riscv_tests: the natives are not builds of the current sources"; exit 1; }
mkdir -p "$OUT"
: > "$OUT/runs.txt"
n=0; bad=0; nsame=0
while IFS=$'\t' read -r test verdict steps minstret; do
  [[ -z "$test" || "$test" == \#* ]] && continue
  n=$((n + 1))
  if [[ ! -f "$T/$test" ]]; then echo "FAIL fast_riscv_tests: no $T/$test"; bad=$((bad + 1)); continue; fi
  line=$("$X" "$T/$test" 2>&1 | tail -1)
  echo "$line" >> "$OUT/runs.txt"
  got3=$(awk '{sub("steps=","",$3); sub("minstret=","",$4); print $2, $3, $4}' <<< "$line")
  if [[ "$got3" != "$verdict $steps $minstret" ]]; then
    echo "FAIL fast_riscv_tests: lift_run $test: '$got3', expected '$verdict $steps $minstret'"
    bad=$((bad + 1))
  fi
  "$Y" "$T/$test" > "$OUT/$test.lockstep.txt" 2>&1
  l2=$(head -1 "$OUT/$test.lockstep.txt")
  echo "$l2" >> "$OUT/runs.txt"
  if [[ "$l2" == "$test SAME steps=$steps verdict=$verdict minstret=$minstret "* ]]; then
    nsame=$((nsame + 1))
  else
    echo "FAIL fast_riscv_tests: fast_lockstep $test: '$l2'"
    sed -n '2,12p' "$OUT/$test.lockstep.txt"
    bad=$((bad + 1))
  fi
done < "$HERE/oracle_riscv_tests.tsv"
[[ $n -gt 0 && $bad -eq 0 ]] || { [[ $n -gt 0 ]] || echo "FAIL fast_riscv_tests: no test listed"; exit 1; }
echo "PASS fast_riscv_tests: $n tests: lift_run gives the table's verdict, steps and minstret on all (rv32uc-p-rvc and rv32mi-p-ma_fetch run compressed instructions); Fast and Arch the same at every step to the end on $nsame"
