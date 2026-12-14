#!/usr/bin/env bash
# rv64_riscv_tests.sh OUT_DIR: LIFT's RV64 simulator (lift_run64, G5c) on riscv-tests, against Sail: the user suites
# in physical (-p-) and virtual-memory (-v-) form, rv64mi-p and rv64si-p (Machine, Supervisor and User modes, Sv39).
#   1. builds lift_run64 natively (build-opt.sh, NO_DEFAULT_ROOTS=1) into NATROOT (default OUT_DIR/natroot);
#   2. `lift_run64 <test>` on every program of oracle_riscv_tests_rv64.tsv ($RISCV_TESTS/<test>): the verdict,
#      steps and minstret of Sail's Lean RV64IMAC model (lift_oracle64), which agree with Spike's verdicts and
#      sail_riscv_sim's steps (the table's header);
#   3. with SAIL_SIM (sail_riscv_sim) set: lift_run64's commit log against sail_riscv_sim's trace (one block per
#      step) with the configuration Sail/intake/configs/rv64imac_lift.json, on every program (commit_diff64.py: the
#      same commits, each with its register, CSR and memory items at physical addresses and every PTE its page walks
#      read).
# ENGINE=<name> (arch, fast or generated) runs lift_run64 with engine:<name>; unset, lift_run64's default engine (arch).
# Prints `PASS rv64_riscv_tests: ...` (exit 0) or one `FAIL ...` line per difference (exit 1).
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../../../.." && pwd)"
OUT="${1:?usage: rv64_riscv_tests.sh OUT_DIR}"
NATROOT="${NATROOT:-$OUT/natroot}"
T="${RISCV_TESTS:?RISCV_TESTS (riscv-tests build/isa) is not set}"
CFG="$HERE/../Sail/intake/configs/rv64imac_lift.json"
mkdir -p "$OUT/logs"
(cd "$ROOT/formal/lean" && NO_DEFAULT_ROOTS=1 ROOT="$NATROOT" bash Futamura_Projection_Scripts/build-opt.sh \
  ../../pass/ISA/RISCV/Sail_Refined_Simulator/sim/lift_run64.lean) > "$OUT/build.log" 2>&1 \
  || { tail -20 "$OUT/build.log"; echo "FAIL rv64_riscv_tests: lift_run64 does not build ($OUT/build.log)"; exit 1; }
X="$NATROOT/nat/lift_run64"
[[ -x "$X" ]] || { echo "FAIL rv64_riscv_tests: no $X"; exit 1; }
: > "$OUT/runs.txt"
n=0; bad=0; npass=0; ndiff=0; nsame=0
while IFS=$'\t' read -r test verdict steps minstret; do
  [[ -z "$test" || "$test" == \#* ]] && continue
  n=$((n + 1))
  if [[ ! -f "$T/$test" ]]; then echo "FAIL rv64_riscv_tests: no $T/$test"; bad=$((bad + 1)); continue; fi
  d="$OUT/logs/$test"
  line=$("$X" "$T/$test" ${ENGINE:+"engine:$ENGINE"} "log:commits:$d.lift" 2>&1 | tail -1)
  echo "$line" >> "$OUT/runs.txt"
  got=$(awk '{sub("steps=","",$3); sub("minstret=","",$4); print $2, $3, $4}' <<< "$line")
  if [[ "$got" != "$verdict $steps $minstret" ]]; then
    echo "FAIL rv64_riscv_tests: lift_run64 $test: '$got', expected '$verdict $steps $minstret'"
    bad=$((bad + 1))
  fi
  [[ "$verdict" == PASS ]] && npass=$((npass + 1))
  if [[ -n "${SAIL_SIM:-}" && -x "${SAIL_SIM:-}" ]]; then
    ndiff=$((ndiff + 1))
    timeout 600 "$SAIL_SIM" --config "$CFG" --trace-instr --trace-reg --trace-mem --trace-platform --trace-step \
      --trace-output "$d.sail" "$T/$test" > "$d.sail.out" 2>&1
    if python3 -I "$HERE/commit_diff64.py" --lift "$d.lift" --sail "$d.sail" --name "$test" > "$d.diff" 2>&1; then
      nsame=$((nsame + 1))
    else
      cat "$d.diff"; echo "FAIL rv64_riscv_tests: $test commit log differs from sail_riscv_sim's"; bad=$((bad + 1))
    fi
  fi
done < "$HERE/oracle_riscv_tests_rv64.tsv"
[[ $n -gt 0 && $bad -eq 0 ]] || { echo "FAIL rv64_riscv_tests: $bad differences in $n programs"; exit 1; }
if [[ $ndiff -gt 0 ]]; then
  echo "PASS rv64_riscv_tests: $n programs with the table's verdict, steps and minstret ($npass PASS, $((n - npass)) expected failures); commit logs the same as sail_riscv_sim's on $nsame of $ndiff"
else
  echo "PASS rv64_riscv_tests: $n programs with the table's verdict, steps and minstret ($npass PASS, $((n - npass)) expected failures); commit logs not compared (SAIL_SIM not set)"
fi
