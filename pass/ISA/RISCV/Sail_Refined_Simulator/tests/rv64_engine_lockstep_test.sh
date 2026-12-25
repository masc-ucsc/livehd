#!/usr/bin/env bash
# rv64_engine_lockstep_test.sh OUT_DIR: LIFT's RV64 engines (LIFTRV64Sail/Engine.lean) through their one interface,
# step by step and as whole runs, against arch and against each other, with no Sail.
#   1. build-opt.sh builds the natives lift_run64 and rv64_engine_lockstep (NO_DEFAULT_ROOTS=1; each links only its
#      own import closure) into NATROOT (default OUT_DIR/natroot; the quick tier shares the LIFT natives root);
#      check_fresh.sh checks they are builds of the current sources;
#   2. the harness's control on fast against arch, arch against fast and generated against arch: 13 perturbations of
#      the first engine's view (pc, a register, x0's stored value, mstatus, satp, minstret, the privilege, a TLB
#      entry, the reservation, the profile, HTIF, the tick count, a memory byte) must each be reported in their
#      field; three broken copies of it (its counters, its commit lines, its run one step short) by the comparison
#      of whole runs; and the copies that break an RV64 detail step by step, in the field they break: the ADDW arm's
#      result zero-extended (in x10, on the self-test wops), the TLB kept across SFENCE.VMA (in a TLB entry, on
#      the self-test sv39: the software TLB for the engines on Fast_Engine's state, Sail's TLB for arch), and for the
#      engines on Fast_Engine's state the superpage's leaf PTE refreshed after a store changed it (in the pc, on the
#      self-test superpage: a store through a 2 MiB page made read-only succeeds where arch faults);
#   3. the directed programs (W instructions, LD/LWU/SD, M and its W forms, LR/SC and AMOs, a timer interrupt, User
#      mode, Supervisor mode under Sv39 with an SFENCE.VMA, Supervisor mode under Sv39 with a 2 MiB and a 1 GiB page
#      and a superpage's leaf changed with no SFENCE.VMA, a program that fails on purpose), every engine of
#      ENGINES against arch and arch against fast, the same at every step and with the expected verdicts;
#   4. 20 random RV64 programs (seeds 1 to 20: RV64I, M, A and their W forms, loads and stores of every width, CSRs,
#      traps, User and Supervisor mode), step by step: fast against arch, every other engine against fast;
#   5. whole runs by each path lift_run64 takes (run, runStats, logRun), on the self-tests and random programs: fast
#      against arch (5 random), every other engine against fast (20 random), the generated dispatches against
#      generated, the block dispatches against the cache dispatch of their code (20 random each): the same end,
#      counters that add up to the steps, the same commit log;
#   6. the self-modifying programs as whole runs, every engine against arch: an instruction rewritten after it ran
#      by SW, SH, SB, by one SD rewriting two instructions, by a SW from another page, by a SW inside a block, and
#      by a SW through another virtual page mapped to the code under Sv39; each program's own check passes (a decode
#      cache must drop what a store overwrites, keyed by the physical address);
#   7. the knob words select the engines by their canonical names: `cache` is fast+cache, `block` fast+block, and a
#      later word overrides (`generated+cache+block` is generated+block);
#   8. with RISCV_TESTS set: every engine of ENGINES against arch, step by step, on the riscv-tests of
#      RV64_LOCKSTEP_TESTS (default below, chosen for the quick tier: loads and stores, the W instructions, M, A, C,
#      the CSRs, traps and misaligned accesses, Supervisor and User mode, and Sv39 programs of the -v- environment),
#      the engines in parallel (JOBS at once, default 3); and lift_run64 on every engine: `engine:<E> stats` (the
#      counters add up to the steps), `engine:<E> log:commits:` (the same commit log as arch's), `engine:<E>
#      knob:misa_ro` (a core profile), on rv64ui-p-add and rv64si-p-csr; unset, this part is not run and the PASS
#      line says so;
#   9. the selector: `lift_run64 <file> engine:<w>` and `rv64_engine_lockstep <w> arch selftest` exit 2 and name the
#      engines there are, before reading any file, for an unknown name and for the old words `cached` and `gen`.
# ENGINES (default: the six knob engines) are the engines run against arch.
# Prints `PASS rv64_engine_lockstep: ...` (exit 0), else one FAIL line per part that failed (exit 1).
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../../../.." && pwd)"
SR="$(cd "$HERE/.." && pwd)"
L="$ROOT/formal/lean"
OUT="${1:?usage: rv64_engine_lockstep_test.sh OUT_DIR}"
NATROOT="${NATROOT:-$OUT/natroot}"
ENGINES="${ENGINES:-fast generated fast+cache generated+cache fast+block generated+block}"
JOBS="${JOBS:-3}"
RV64_LOCKSTEP_TESTS="${RV64_LOCKSTEP_TESTS:-rv64ui-p-ld rv64ui-p-lwu rv64ui-p-sd rv64ui-p-sb rv64ui-p-addw
  rv64ui-p-sraw rv64ui-p-srliw rv64ui-p-jalr rv64um-p-mulhsu rv64um-p-divw rv64um-p-remuw rv64ua-p-amoadd_d
  rv64ua-p-lrsc rv64uc-p-rvc rv64mi-p-csr rv64mi-p-illegal rv64mi-p-ma_fetch rv64mi-p-ld-misaligned rv64ui-p-ma_data
  rv64si-p-csr rv64si-p-dirty rv64si-p-scall rv64ui-v-ld rv64ui-v-sd rv64ua-v-amoadd_d rv64uc-v-rvc}"
ALL_ENGINES="fast, arch, generated, fast+cache, generated+cache, fast+block, generated+block"
mkdir -p "$OUT"
(cd "$L" && NO_DEFAULT_ROOTS=1 ROOT="$NATROOT" bash Futamura_Projection_Scripts/build-opt.sh \
  "$SR/sim/lift_run64.lean" "$SR/tests/rv64_engine_lockstep.lean") > "$OUT/build.log" 2>&1 \
  || { echo "FAIL rv64_engine_lockstep: build-opt.sh (log $OUT/build.log)"; exit 1; }
bash "$ROOT/pass/lean/tools/tests/check_fresh.sh" "$ROOT" "$NATROOT/nat" lift_run64 rv64_engine_lockstep \
  || { echo "FAIL rv64_engine_lockstep: the natives are not builds of the current sources"; exit 1; }
X="$NATROOT/nat/rv64_engine_lockstep"
R="$NATROOT/nat/lift_run64"
bad=0
check() { # <name> <pattern of the PASS line>: the result of a part run into $OUT/<name>.txt with exit code $rc
  local name=$1 pat=$2
  if [[ $rc -ne 0 ]] || ! grep -qE "$pat" "$OUT/$name.txt"; then
    echo "FAIL rv64_engine_lockstep: $name (exit $rc; $OUT/$name.txt: $(grep -m1 -E 'FAIL|DIFF|MISSED|ERROR' "$OUT/$name.txt"))"
    bad=1
  else
    grep -E "$pat" "$OUT/$name.txt"
  fi
}
part() { # <name> <pattern of the PASS line> <args...>
  local name=$1 pat=$2; shift 2
  "$X" "$@" > "$OUT/$name.txt" 2>&1; rc=$?
  check "$name" "$pat"
}
re() { sed 's/+/\\+/g' <<< "$1"; }  # an engine's name in a pattern
nm() { echo "${1//+/_}"; }           # an engine's name in a file name
codeOf() { case "$1" in generated*) echo generated ;; *) echo fast ;; esac; }
# 2. the control
part control_fast_arch '^PASS rv64_engine_lockstep_control: fast against arch: ' fast arch control
part control_arch_fast '^PASS rv64_engine_lockstep_control: arch against fast: ' arch fast control
part control_generated_arch '^PASS rv64_engine_lockstep_control: generated against arch: ' generated arch control
# 3.-6. per engine
part selftest_arch_fast '^PASS rv64_engine_lockstep_selftest: arch against fast: ' arch fast selftest
part random_fast_arch '^PASS rv64_engine_lockstep_random: fast against arch: ' fast arch random count:20 steps:3000 seed:1 body:1000
part runs_fast_arch '^PASS rv64_engine_lockstep_runs: fast against arch: ' fast arch runs count:5 steps:3000 seed:1 body:1000
for e in $ENGINES; do
  n=$(nm "$e"); p=$(re "$e")
  part "selftest_${n}_arch" "^PASS rv64_engine_lockstep_selftest: $p against arch: " "$e" arch selftest
  part "smc_${n}_arch" "^PASS rv64_engine_lockstep_smc: $p against arch: " "$e" arch smc
  if [[ "$e" != fast ]]; then
    part "random_${n}_fast" "^PASS rv64_engine_lockstep_random: $p against fast: " "$e" fast random count:20 steps:3000 seed:1 body:1000
    part "runs_${n}_fast" "^PASS rv64_engine_lockstep_runs: $p against fast: " "$e" fast runs count:20 steps:3000 seed:1 body:1000
  fi
  c=$(codeOf "$e")
  case "$e" in
    generated+cache|generated+block)
      part "runs_${n}_generated" "^PASS rv64_engine_lockstep_runs: $p against generated: " "$e" generated runs count:20 steps:3000 seed:1 body:1000 ;;
  esac
  case "$e" in
    *+block)
      part "runs_${n}_${c}_cache" "^PASS rv64_engine_lockstep_runs: $p against $c\\+cache: " "$e" "$c+cache" runs count:20 steps:3000 seed:1 body:1000 ;;
  esac
done
# 7. the knob words
part knob_cache '^PASS rv64_engine_lockstep_selftest: fast\+cache against arch: ' cache arch selftest
part knob_block '^PASS rv64_engine_lockstep_selftest: fast\+block against arch: ' block arch selftest
part knobs_override '^PASS rv64_engine_lockstep_selftest: generated\+block against fast: ' generated+cache+block fast+step selftest
# 8. riscv-tests
nelf=0
if [[ -n "${RISCV_TESTS:-}" && -d "${RISCV_TESTS:-}" ]]; then
  elfs=()
  for t in $RV64_LOCKSTEP_TESTS; do
    if [[ -f "$RISCV_TESTS/$t" ]]; then elfs+=("$RISCV_TESTS/$t")
    else echo "FAIL rv64_engine_lockstep: no $RISCV_TESTS/$t"; bad=1; fi
  done
  nelf=${#elfs[@]}
  pids=()
  for e in $ENGINES; do
    while [[ $(jobs -rp | wc -l) -ge $JOBS ]]; do wait -n; done
    "$X" "$e" arch "${elfs[@]}" max:200000 > "$OUT/elf_$(nm "$e")_arch.txt" 2>&1 &
    pids+=("$!")
  done
  k=0
  for e in $ENGINES; do
    wait "${pids[$k]}"; rc=$?; k=$((k + 1))
    check "elf_$(nm "$e")_arch" "^PASS rv64_engine_lockstep_elf: $(re "$e") against arch: $nelf programs"
  done
  # lift_run64 on every engine: stats, the commit log, a core profile
  for t in rv64ui-p-add rv64si-p-csr; do
    "$R" "$RISCV_TESTS/$t" engine:arch "log:commits:$OUT/log_${t}_arch.txt" > "$OUT/run_${t}_arch_log.txt" 2>&1
    for e in $ENGINES; do
      n=$(nm "$e")
      "$R" "$RISCV_TESTS/$t" "engine:$e" stats > "$OUT/run_${t}_${n}_stats.txt" 2>&1; rc=$?
      line=$(tail -1 "$OUT/run_${t}_${n}_stats.txt")
      steps=$(sed -n 's/.* steps=\([0-9]*\) .*/\1/p' <<< "$line")
      read -r cnt slow <<< "$(tr ' ' '\n' <<< "$line" | awk -F= -v e="$e" '$1 == e { c = $2 } $1 == "slow" { s = $2 } END { print c, s }')"
      if [[ $rc -ne 0 || "$line" != *" PASS "* || -z "$steps" || -z "$cnt" || -z "$slow" || $((cnt + slow)) -ne $steps ]]; then
        echo "FAIL rv64_engine_lockstep: lift_run64 $t engine:$e stats ($OUT/run_${t}_${n}_stats.txt: $line)"; bad=1
      fi
      "$R" "$RISCV_TESTS/$t" "engine:$e" "log:commits:$OUT/log_${t}_${n}.txt" > "$OUT/run_${t}_${n}_log.txt" 2>&1; rc=$?
      if [[ $rc -ne 0 ]] || ! cmp -s "$OUT/log_${t}_${n}.txt" "$OUT/log_${t}_arch.txt" || [[ ! -s "$OUT/log_${t}_arch.txt" ]]; then
        echo "FAIL rv64_engine_lockstep: lift_run64 $t engine:$e log:commits: is not arch's log"; bad=1
      fi
      "$R" "$RISCV_TESTS/$t" "engine:$e" knob:misa_ro > "$OUT/run_${t}_${n}_misa_ro.txt" 2>&1; rc=$?
      if [[ $rc -ne 0 ]]; then echo "FAIL rv64_engine_lockstep: lift_run64 $t engine:$e knob:misa_ro (exit $rc)"; bad=1; fi
    done
  done
  [[ $bad -eq 0 ]] && echo "lift_run64 on ${ENGINES// /, }: stats (counters adding up to the steps), the commit log (arch's text), knob:misa_ro, on rv64ui-p-add and rv64si-p-csr"
fi
# 9. the selector
for w in nope cached gen; do
  want="unknown engine $w (engines: $ALL_ENGINES)"
  "$R" "$OUT/no_such.elf" "engine:$w" > "$OUT/select_lift_run64_$w.txt" 2>&1; rc=$?
  if [[ $rc -ne 2 ]] || ! grep -qxF "$want" "$OUT/select_lift_run64_$w.txt"; then
    echo "FAIL rv64_engine_lockstep: lift_run64 engine:$w (exit $rc; $OUT/select_lift_run64_$w.txt)"; bad=1
  fi
  "$X" "$w" arch selftest > "$OUT/select_lockstep_$w.txt" 2>&1; rc=$?
  if [[ $rc -ne 2 ]] || ! grep -qxF "$want" "$OUT/select_lockstep_$w.txt"; then
    echo "FAIL rv64_engine_lockstep: rv64_engine_lockstep $w (exit $rc; $OUT/select_lockstep_$w.txt)"; bad=1
  fi
done
[[ $bad -eq 0 ]] || exit 1
if [[ $nelf -gt 0 ]]; then elftext="$nelf riscv-tests step by step against arch and lift_run64's stats, commit log and profile on each"
else elftext="riscv-tests not run (RISCV_TESTS not set)"; fi
echo "PASS rv64_engine_lockstep: the harness's control (13 view perturbations, 3 broken run paths, the ADDW and SFENCE.VMA breaks, and the superpage break on fast and generated) on fast and generated against arch and arch against fast; for each of ${ENGINES// /, }: the self-tests and 8 self-modifying programs against arch, 20 random programs step by step and whole runs, and $elftext; the knob words; the selector's refusal of an unknown engine and of the old words cached and gen (results in $OUT)"
