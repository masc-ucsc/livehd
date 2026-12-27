#!/usr/bin/env bash
# rv64_riscv_tests.sh OUT_DIR: LIFT's RV64 simulator (lift_run64, G5c) on riscv-tests, against Sail: the user suites
# in physical (-p-) and virtual-memory (-v-) form, rv64mi-p and rv64si-p (Machine, Supervisor and User modes, Sv39).
#   1. builds lift_run64 natively (build-opt.sh, NO_DEFAULT_ROOTS=1) into NATROOT (default OUT_DIR/natroot);
#   2. `lift_run64 <test>` on every program of oracle_riscv_tests_rv64.tsv ($RISCV_TESTS/<test>): the verdict,
#      steps and minstret of Sail's Lean RV64IMAC model (lift_oracle64), which agree with Spike's verdicts and
#      sail_riscv_sim's steps (the table's header); once with the commit log (the engine one step at a time,
#      `IsaEngine.logRun`) and once without it (the engine's own compiled run, the loop a timing run measures);
#   3. with SAIL_SIM (sail_riscv_sim) set: lift_run64's commit log against sail_riscv_sim's trace (one block per
#      step) with the configuration Sail/intake/configs/rv64imac_lift.json, on every program (commit_diff64.py: the
#      same commits, each with its register, CSR and memory items at physical addresses and every PTE its page walks
#      read);
#   4. `lift_run64 <test> check:class` on every program of rv64_class_riscv_tests.tsv, once: the class check (every step
#      in the class StepOK64 the theorems about the whole machine assume, or the first condition outside it) gives
#      the table's `inside` or `outside why=<condition>`.
# ENGINES="<name>..." runs lift_run64 with engine:<name> for each engine in turn (any name lift_run64 takes: arch, fast,
# generated, fast+cache, generated+cache, fast+block, generated+block, or another knob spelling), each on every
# program, each with its own logs (OUT_DIR/logs/<engine>/); sail_riscv_sim runs once per program, its trace shared by
# the engines. ENGINE=<name> is ENGINES with one name. Unset, lift_run64's default engine (no engine: option).
# Prints one `PASS rv64_riscv_tests: <engine>: ...` line per engine and `PASS rv64_riscv_tests: ...` (exit 0), or one
# `FAIL ...` line per difference (exit 1).
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../../../.." && pwd)"
OUT="${1:?usage: rv64_riscv_tests.sh OUT_DIR}"
NATROOT="${NATROOT:-$OUT/natroot}"
T="${RISCV_TESTS:?RISCV_TESTS (riscv-tests build/isa) is not set}"
CFG="$HERE/../Sail/intake/configs/rv64imac_lift.json"
ENGINES="${ENGINES:-${ENGINE:-default}}"
mkdir -p "$OUT/logs/sail"
(cd "$ROOT/formal/lean" && NO_DEFAULT_ROOTS=1 ROOT="$NATROOT" bash Futamura_Projection_Scripts/build-opt.sh \
  ../../pass/ISA/RISCV/Sail_Refined_Simulator/sim/lift_run64.lean) > "$OUT/build.log" 2>&1 \
  || { tail -20 "$OUT/build.log"; echo "FAIL rv64_riscv_tests: lift_run64 does not build ($OUT/build.log)"; exit 1; }
X="$NATROOT/nat/lift_run64"
[[ -x "$X" ]] || { echo "FAIL rv64_riscv_tests: no $X"; exit 1; }
total_bad=0
summary=()
for e in $ENGINES; do
  en="${e//+/_}"
  eopt=(); [[ "$e" != default ]] && eopt=("engine:$e")
  L="$OUT/logs/$en"
  mkdir -p "$L"
  : > "$OUT/runs_$en.txt"
  n=0; bad=0; npass=0; ndiff=0; nsame=0
  while IFS=$'\t' read -r test verdict steps minstret; do
    [[ -z "$test" || "$test" == \#* ]] && continue
    n=$((n + 1))
    if [[ ! -f "$T/$test" ]]; then echo "FAIL rv64_riscv_tests: no $T/$test"; bad=$((bad + 1)); continue; fi
    d="$L/$test"
    line=$("$X" "$T/$test" "${eopt[@]}" "log:commits:$d.lift" 2>&1 | tail -1)
    echo "$line" >> "$OUT/runs_$en.txt"
    got=$(awk '{sub("steps=","",$3); sub("minstret=","",$4); print $2, $3, $4}' <<< "$line")
    if [[ "$got" != "$verdict $steps $minstret" ]]; then
      echo "FAIL rv64_riscv_tests: $e: lift_run64 $test: '$got', expected '$verdict $steps $minstret'"
      bad=$((bad + 1))
    fi
    line=$("$X" "$T/$test" "${eopt[@]}" 2>&1 | tail -1)
    got=$(awk '{sub("steps=","",$3); sub("minstret=","",$4); print $2, $3, $4}' <<< "$line")
    if [[ "$got" != "$verdict $steps $minstret" ]]; then
      echo "FAIL rv64_riscv_tests: $e: lift_run64 $test without a log: '$got', expected '$verdict $steps $minstret'"
      bad=$((bad + 1))
    fi
    [[ "$verdict" == PASS ]] && npass=$((npass + 1))
    if [[ -n "${SAIL_SIM:-}" && -x "${SAIL_SIM:-}" ]]; then
      ndiff=$((ndiff + 1))
      s="$OUT/logs/sail/$test.sail"
      if [[ ! -s "$s" ]]; then
        timeout 600 "$SAIL_SIM" --config "$CFG" --trace-instr --trace-reg --trace-mem --trace-platform --trace-step \
          --trace-output "$s" "$T/$test" > "$s.out" 2>&1
      fi
      if python3 -I "$HERE/commit_diff64.py" --lift "$d.lift" --sail "$s" --name "$test" > "$d.diff" 2>&1; then
        nsame=$((nsame + 1))
      else
        cat "$d.diff"; echo "FAIL rv64_riscv_tests: $e: $test commit log differs from sail_riscv_sim's"; bad=$((bad + 1))
      fi
    fi
  done < "$HERE/oracle_riscv_tests_rv64.tsv"
  if [[ $n -eq 0 || $bad -ne 0 ]]; then
    echo "FAIL rv64_riscv_tests: $e: $bad differences in $n programs"; total_bad=$((total_bad + 1)); continue
  fi
  if [[ $ndiff -gt 0 ]]; then logtext="commit logs the same as sail_riscv_sim's on $nsame of $ndiff"
  else logtext="commit logs not compared (SAIL_SIM not set)"; fi
  echo "PASS rv64_riscv_tests: $e: $n programs with the table's verdict, steps and minstret, with and without a commit log ($npass PASS, $((n - npass)) expected failures); $logtext"
  summary+=("$e")
done
# the class check, once (it runs the model's own loop, whatever the engine)
cn=0; cin=0; cbad=0
: > "$OUT/class.txt"
while IFS=$'\t' read -r test want; do
  [[ -z "$test" || "$test" == \#* ]] && continue
  cn=$((cn + 1))
  line=$("$X" "$T/$test" check:class 2>&1 | tail -1)
  echo "$line" >> "$OUT/class.txt"
  got=$(sed -n 's/.* class=\(inside\|outside\).*/\1/p' <<< "$line")
  why=$(sed -n 's/.* \(why=[a-z_]*\).*/\1/p' <<< "$line")
  [[ "$got" == inside ]] && cin=$((cin + 1))
  [[ "$got" == outside ]] && got="outside $why"
  if [[ "$got" != "$want" ]]; then
    echo "FAIL rv64_riscv_tests: lift_run64 $test check:class: '$got', expected '$want' ($line)"; cbad=$((cbad + 1))
  fi
done < "$HERE/rv64_class_riscv_tests.tsv"
if [[ $cn -eq 0 || $cbad -ne 0 ]]; then
  echo "FAIL rv64_riscv_tests: check:class: $cbad differences in $cn programs"; total_bad=$((total_bad + 1))
fi
[[ $total_bad -eq 0 ]] || exit 1
echo "PASS rv64_riscv_tests: ${#summary[@]} engine$([[ ${#summary[@]} -ne 1 ]] && echo s) (${summary[*]}), each on every program of the table with its verdict, steps and minstret$([[ -n "${SAIL_SIM:-}" && -x "${SAIL_SIM:-}" ]] && echo ", its commit log the same as sail_riscv_sim's" || echo "; commit logs not compared (SAIL_SIM not set)"); check:class as rv64_class_riscv_tests.tsv on $cn programs ($cin inside)"
