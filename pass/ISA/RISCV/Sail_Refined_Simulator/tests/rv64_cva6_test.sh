#!/usr/bin/env bash
# rv64_cva6_test.sh OUT_DIR: the Linux CVA6 (cv64a6_imafdc_sv39) against LIFT's RV64 simulator, commit by commit
# (LIFT G5c stage 1). For every program of cva6_expected.tsv ($RISCV_TESTS/<test>):
#   1. `lift_run64 <test> log:commits:<file>` (NATROOT/nat/lift_run64, NATROOT default OUT_DIR/natroot; built here
#      when missing, as rv64_riscv_tests.sh builds it);
#   2. the core's RVFI trace: with CVA6_WORK (a folder cva6/build.sh built), cva6/run_cva6.sh runs the Verilator
#      model; or, with CVA6_TRACES, the trace <CVA6_TRACES>/<test>/rvfi_trace.txt of an earlier run;
#   3. cva6_compare.py: every event (retired instruction: privilege, pc, instruction, register write, memory
#      access; exception; interrupt), the core's two commit ports ordered by rvfi_order, each difference in an
#      explained class or the end of the comparison; the result must be cva6_expected.tsv's (SAME, or DIFF at the
#      recorded event, for the recorded reason: a core deviation or out of stage 1's scope).
# Without CVA6_WORK and CVA6_TRACES it prints `SKIP rv64_cva6_test: ...` and exits 0: the quick tier never needs CVA6.
# Prints `PASS rv64_cva6_test: ...` (exit 0) or one `FAIL ...` line per difference (exit 1).
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../../../.." && pwd)"
OUT="${1:?usage: rv64_cva6_test.sh OUT_DIR}"
if [[ -z "${CVA6_WORK:-}" && -z "${CVA6_TRACES:-}" ]]; then
  echo "SKIP rv64_cva6_test: neither CVA6_WORK (a CVA6 build, tests/cva6/build.sh) nor CVA6_TRACES is set"
  exit 0
fi
NATROOT="${NATROOT:-$OUT/natroot}"
T="${RISCV_TESTS:?RISCV_TESTS (riscv-tests build/isa) is not set}"
mkdir -p "$OUT/logs" "$OUT/cva6"
X="$NATROOT/nat/lift_run64"
if [[ ! -x "$X" ]]; then
  (cd "$ROOT/formal/lean" && NO_DEFAULT_ROOTS=1 ROOT="$NATROOT" bash Futamura_Projection_Scripts/build-opt.sh \
    ../../pass/ISA/RISCV/Sail_Refined_Simulator/sim/lift_run64.lean) > "$OUT/build.log" 2>&1 \
    || { echo "FAIL rv64_cva6_test: lift_run64 does not build ($OUT/build.log)"; exit 1; }
fi
n=0; bad=0; nsame=0; ndiv=0; events=0
declare -A CLS=()
while IFS=$'\t' read -r test expected cls reason; do
  [[ -z "$test" || "$test" == \#* ]] && continue
  n=$((n + 1))
  d="$OUT/logs/$test"
  "$X" "$T/$test" "log:commits:$d.lift" > "$d.lift.out" 2>&1
  if [[ -n "${CVA6_WORK:-}" ]]; then
    CVA6_WORK="$CVA6_WORK" bash "$HERE/cva6/run_cva6.sh" "$T/$test" "$OUT/cva6/$test" > "$OUT/cva6/$test.out" 2>&1
    trace="$OUT/cva6/$test/rvfi_trace.txt"
  else
    trace="$CVA6_TRACES/$test/rvfi_trace.txt"
  fi
  if [[ ! -s "$trace" ]]; then echo "FAIL rv64_cva6_test: no RVFI trace for $test ($trace)"; bad=$((bad + 1)); continue; fi
  python3 -I "$HERE/cva6_compare.py" --lift "$d.lift" --rvfi "$trace" --name "$test" --json "$d.json" > "$d.cmp" 2>&1
  got=$(python3 -I -c "import json,sys; d=json.load(open(sys.argv[1])); \
print('SAME' if d['same'] else 'DIFF@%d' % d['first_divergence']['event'], d['compared'])" "$d.json")
  events=$((events + ${got##* }))
  if [[ "${got%% *}" != "$expected" ]]; then
    cat "$d.cmp"; echo "FAIL rv64_cva6_test: $test gives ${got%% *}, expected $expected ($reason)"; bad=$((bad + 1))
  elif [[ "$expected" == SAME ]]; then nsame=$((nsame + 1))
  else ndiv=$((ndiv + 1)); CLS[$cls]=$(( ${CLS[$cls]:-0} + 1 ))
  fi
done < "$HERE/cva6_expected.tsv"
[[ $n -gt 0 && $bad -eq 0 ]] || { echo "FAIL rv64_cva6_test: $bad of $n programs not as expected"; exit 1; }
summary=""; for c in "${!CLS[@]}"; do summary+="$c ${CLS[$c]}, "; done
echo "PASS rv64_cva6_test: $n programs, $events events compared; $nsame the same up to the explained classes, $ndiv diverging as recorded (${summary%, })"
