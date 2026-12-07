#!/usr/bin/env bash
# fast_diff_test.sh OUT_DIR: LIFT's commit log against Spike's and sail_riscv_sim's, on the rv32ui, rv32um,
# rv32mi and rv32uc programs of oracle_riscv_tests.tsv ($RISCV_TESTS/<test>).
#   - lift_run <test> log:commits:<file> (formats/commit_log.md);
#   - $SPIKE --isa=rv32imc_zicsr_zifencei_zicntr --priv=m --pmpregions=0 --triggers=0 --log-commits
#     <test>: the configuration's extensions, Machine mode only, no PMP entries and no debug
#     triggers, as Sail/intake/configs/rv32imc_lift.json has them (with Spike's defaults, U and S
#     mode, 16 PMP entries and 4 triggers, the programs take other paths: they run in U mode,
#     pmpaddr0 is writable, rv32mi-p-breakpoint sets a trigger);
#   - $SAIL_SIM --config Sail/intake/configs/rv32imc_lift.json --trace-instr --trace-reg --trace-mem
#     --trace-platform <test>;
#   - commit_diff.py compares them: equal, or each difference in one of its explained classes
#     (Spike's boot ROM, Spike's HTIF exit loop, Spike's tcontrol CSR, Spike's tselect read-back,
#     counter and machine information CSR values). Every program runs to its end: LIFT runs the
#     compressed instructions of rv32uc-p-rvc and rv32mi-p-ma_fetch (16-bit commit lines) since
#     milestone M4's C slice, and a run that stops UNSUPPORTED fails.
# Needs NATROOT/nat/lift_run (NATROOT default OUT_DIR/natroot; fast_lockstep_test.sh builds it).
# Prints one line per program and pair, then `PASS fast_diff_test: ...` (exit 0) or `FAIL ...` (exit 1).
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../../../.." && pwd)"
OUT="${1:?usage: fast_diff_test.sh OUT_DIR}"
NATROOT="${NATROOT:-$OUT/natroot}"
T="${RISCV_TESTS:?RISCV_TESTS (riscv-tests build/isa) is not set}"
SPIKE="${SPIKE:?SPIKE (the spike binary) is not set}"
SAIL_SIM="${SAIL_SIM:?SAIL_SIM (sail_riscv_sim) is not set}"
CFG="$HERE/../Sail/intake/configs/rv32imc_lift.json"
X="$NATROOT/nat/lift_run"
[[ -x "$X" ]] || { echo "FAIL fast_diff_test: no $X (run fast_lockstep_test.sh first)"; exit 1; }
bash "$ROOT/pass/lean/tools/tests/check_fresh.sh" "$ROOT" "$NATROOT/nat" lift_run \
  || { echo "FAIL fast_diff_test: lift_run is not a build of the current sources"; exit 1; }
mkdir -p "$OUT/logs"
n=0; bad=0
declare -A NOTES=()
while IFS=$'\t' read -r test _; do
  [[ -z "$test" || "$test" == \#* ]] && continue
  case "$test" in rv32ui-*|rv32um-*|rv32mi-*|rv32uc-*) ;; *) continue ;; esac
  n=$((n + 1))
  d="$OUT/logs/$test"
  line=$("$X" "$T/$test" "log:commits:$d.lift" 2>&1 | tail -1)
  timeout 120 "$SPIKE" --isa=rv32imc_zicsr_zifencei_zicntr --priv=m --pmpregions=0 --triggers=0 --log-commits "$T/$test" \
    > /dev/null 2> "$d.spike"
  timeout 600 "$SAIL_SIM" --config "$CFG" --trace-instr --trace-reg --trace-mem --trace-platform \
    --trace-output "$d.sail" "$T/$test" > "$d.sail.out" 2>&1
  if [[ "$line" == *UNSUPPORTED* ]]; then
    echo "FAIL fast_diff_test: lift_run $test stopped: '$line'"; bad=$((bad + 1))
  fi
  python3 -I "$HERE/commit_diff.py" --lift "$d.lift" --spike "$d.spike" --sail "$d.sail" --name "$test" \
    > "$d.diff" 2>&1 || bad=$((bad + 1))
  cat "$d.diff"
done < "$HERE/oracle_riscv_tests.tsv"
summary=$(grep -hoE '\((.*)\)$' "$OUT"/logs/*.diff | tr -d '()' | tr ';,' '\n\n' | sed 's/^ *//' \
  | awk 'NF == 2 && $2 ~ /^[0-9]+$/ { s[$1] += $2 } END { for (k in s) printf "%s %d, ", k, s[k] }' | sed 's/, $//')
[[ $n -gt 0 && $bad -eq 0 ]] || { echo "FAIL fast_diff_test: $bad of $n programs with unexplained differences"; exit 1; }
echo "PASS fast_diff_test: $n programs, LIFT's commit log the same as Spike's and sail_riscv_sim's up to the explained classes ($summary)"
