#!/usr/bin/env bash
# rv64_engine_lockstep_test.sh OUT_DIR: LIFT's RV64 engines (LIFTRV64Sail/Engine.lean) through their one interface,
# step by step against arch, with no Sail.
#   1. build-opt.sh builds the native rv64_engine_lockstep (NO_DEFAULT_ROOTS=1; it links only its own import
#      closure) into NATROOT (default OUT_DIR/natroot; the quick tier shares the LIFT natives root);
#      check_fresh.sh checks it is a build of the current sources;
#   2. the harness's control, `rv64_engine_lockstep <E> arch control` for every engine E of ENGINES and
#      `arch fast control` (both orders): 13 perturbations of the first engine's view (pc, a register, x0's stored
#      value, mstatus, satp, minstret, the privilege, a TLB entry, the reservation, the profile, HTIF, the tick count,
#      a memory byte) must each be reported in their field; three broken copies of it (its counters, its commit
#      lines, its run one step short) by the comparison of whole runs; and two copies that break an RV64 detail
#      step by step, in the field they break: the ADDW arm's result zero-extended (in x10, on the self-test wops)
#      and the TLB kept across SFENCE.VMA (in a TLB entry, on the self-test sv39: the software TLB for the engines
#      on Fast_Engine's state, Sail's TLB for arch);
#   3. the directed programs (W instructions, LD/LWU/SD, M and its W forms, LR/SC and AMOs, a timer interrupt, User
#      mode, Supervisor mode under Sv39 with an SFENCE.VMA, a program that fails on purpose), every engine against
#      arch and arch against fast, the same at every step and with the expected verdicts;
#   4. 20 random RV64 programs per engine (seeds 1 to 20: RV64I, M, A and their W forms, loads and stores of every
#      width, CSRs, traps, User and Supervisor mode), step by step against arch;
#   5. whole runs by each path lift_run64 takes (run, runStats, logRun) on the self-tests and 5 random programs, per
#      engine against arch: the same end, counters that add up to the steps, the same commit log;
#   6. with RISCV_TESTS set: every engine against arch, step by step, on the riscv-tests of RV64_LOCKSTEP_TESTS
#      (default below: loads and stores, the W instructions, M, A, C, the CSRs, traps and misaligned accesses,
#      Supervisor and User mode, and Sv39 programs of the -v- environment); unset, this part is not run and the
#      PASS line says so;
#   7. the selector: `rv64_engine_lockstep nope arch selftest` exits 2 and names the engines there are.
# ENGINES (default `fast generated`) are the engines run against arch.
# Prints `PASS rv64_engine_lockstep: ...` (exit 0), else one FAIL line per part that failed (exit 1).
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../../../.." && pwd)"
SR="$(cd "$HERE/.." && pwd)"
L="$ROOT/formal/lean"
OUT="${1:?usage: rv64_engine_lockstep_test.sh OUT_DIR}"
NATROOT="${NATROOT:-$OUT/natroot}"
ENGINES="${ENGINES:-fast generated}"
RV64_LOCKSTEP_TESTS="${RV64_LOCKSTEP_TESTS:-rv64ui-p-ld rv64ui-p-lw rv64ui-p-lwu rv64ui-p-lbu rv64ui-p-sd rv64ui-p-sw
  rv64ui-p-sb rv64ui-p-addw rv64ui-p-addiw rv64ui-p-subw rv64ui-p-sllw rv64ui-p-sraw rv64ui-p-srliw rv64ui-p-jalr
  rv64um-p-mul rv64um-p-mulhsu rv64um-p-mulw rv64um-p-div rv64um-p-divw rv64um-p-remuw rv64ua-p-amoadd_d
  rv64ua-p-amoswap_w rv64ua-p-lrsc rv64uc-p-rvc rv64mi-p-csr rv64mi-p-mcsr rv64mi-p-zicntr rv64si-p-csr
  rv64mi-p-scall rv64mi-p-illegal rv64mi-p-breakpoint rv64mi-p-ma_addr rv64mi-p-ma_fetch rv64mi-p-ld-misaligned
  rv64mi-p-sd-misaligned rv64ui-p-ma_data rv64si-p-scall rv64si-p-dirty rv64si-p-wfi rv64si-p-sbreak
  rv64si-p-icache-alias rv64ui-v-add rv64ui-v-ld rv64ui-v-sd rv64ui-v-sw rv64ui-v-addw rv64um-v-divw rv64ua-v-lrsc
  rv64ua-v-amoadd_d rv64uc-v-rvc rv64ui-v-fence_i}"
mkdir -p "$OUT"
(cd "$L" && NO_DEFAULT_ROOTS=1 ROOT="$NATROOT" bash Futamura_Projection_Scripts/build-opt.sh \
  "$SR/tests/rv64_engine_lockstep.lean") > "$OUT/build.log" 2>&1 \
  || { echo "FAIL rv64_engine_lockstep: build-opt.sh (log $OUT/build.log)"; exit 1; }
bash "$ROOT/pass/lean/tools/tests/check_fresh.sh" "$ROOT" "$NATROOT/nat" rv64_engine_lockstep \
  || { echo "FAIL rv64_engine_lockstep: the native is not a build of the current sources"; exit 1; }
X="$NATROOT/nat/rv64_engine_lockstep"
bad=0
part() { # <name> <pattern of the PASS line> <args...>
  local name=$1 pat=$2 rc; shift 2
  "$X" "$@" > "$OUT/$name.txt" 2>&1; rc=$?
  if [[ $rc -ne 0 ]] || ! grep -qE "$pat" "$OUT/$name.txt"; then
    echo "FAIL rv64_engine_lockstep: $name (exit $rc; $OUT/$name.txt: $(grep -m1 -E 'FAIL|DIFF|MISSED|ERROR' "$OUT/$name.txt"))"
    bad=1
  else
    grep -E "$pat" "$OUT/$name.txt"
  fi
}
re() { sed 's/+/\\+/g' <<< "$1"; }  # an engine's name in a pattern
part control_arch_fast '^PASS rv64_engine_lockstep_control: arch against fast: ' arch fast control
part selftest_arch_fast '^PASS rv64_engine_lockstep_selftest: arch against fast: ' arch fast selftest
for e in $ENGINES; do
  n=${e//+/_}
  part "control_${n}_arch" "^PASS rv64_engine_lockstep_control: $(re "$e") against arch: " "$e" arch control
  part "selftest_${n}_arch" "^PASS rv64_engine_lockstep_selftest: $(re "$e") against arch: " "$e" arch selftest
  part "random_${n}_arch" "^PASS rv64_engine_lockstep_random: $(re "$e") against arch: " "$e" arch random \
    count:20 steps:3000 seed:1 body:1000
  part "runs_${n}_arch" "^PASS rv64_engine_lockstep_runs: $(re "$e") against arch: " "$e" arch runs \
    count:5 steps:3000 seed:1 body:1000
done
nelf=0
if [[ -n "${RISCV_TESTS:-}" && -d "${RISCV_TESTS:-}" ]]; then
  elfs=()
  for t in $RV64_LOCKSTEP_TESTS; do
    if [[ -f "$RISCV_TESTS/$t" ]]; then elfs+=("$RISCV_TESTS/$t")
    else echo "FAIL rv64_engine_lockstep: no $RISCV_TESTS/$t"; bad=1; fi
  done
  nelf=${#elfs[@]}
  for e in $ENGINES; do
    part "elf_${e//+/_}_arch" "^PASS rv64_engine_lockstep_elf: $(re "$e") against arch: $nelf programs" "$e" arch \
      "${elfs[@]}" max:200000
  done
fi
want="unknown engine nope (engines: fast, arch, generated)"
"$X" nope arch selftest > "$OUT/select_nope.txt" 2>&1; rc=$?
if [[ $rc -ne 2 ]] || ! grep -qxF "$want" "$OUT/select_nope.txt"; then
  echo "FAIL rv64_engine_lockstep: rv64_engine_lockstep nope (exit $rc; $OUT/select_nope.txt)"; bad=1
fi
[[ $bad -eq 0 ]] || exit 1
if [[ $nelf -gt 0 ]]; then elftext="$nelf riscv-tests step by step"
else elftext="riscv-tests not run (RISCV_TESTS not set)"; fi
echo "PASS rv64_engine_lockstep: the harness's control (13 view perturbations, 3 broken run paths, the ADDW and SFENCE.VMA breaks) on arch against fast and on each of ${ENGINES// /, } against arch; the self-tests, 20 random programs, whole runs and $elftext, each of ${ENGINES// /, } against arch; the self-tests with arch against fast; the selector's refusal of an unknown engine (results in $OUT)"
