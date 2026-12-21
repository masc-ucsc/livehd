#!/usr/bin/env bash
# engine_lockstep_test.sh OUT_DIR: LIFT's RISC-V engines (LIFTRV32Sail/Engine.lean) through their one
# interface, with no Sail and no program file.
#   1. build-opt.sh builds the natives lift_run, fast_lockstep and engine_lockstep (NO_DEFAULT_ROOTS=1;
#      each links only its own import closure, so lift_run carries no test code)
#      into NATROOT (default OUT_DIR/natroot; the quick tier shares fast_lockstep_test.sh's);
#      check_fresh.sh checks they are builds of the current sources;
#   2. `engine_lockstep fast arch control` and `engine_lockstep arch fast control`: the harness's
#      control on both orders: nine perturbations of the first engine's view must each be reported
#      in their field, and three broken copies of it (its counters, its commit lines, its run) by
#      the comparison of whole runs;
#   3. `engine_lockstep arch fast selftest`: the directed programs, the harness the other way round
#      (arch under test, fast giving each step's instruction), the same at every step;
#   4. `engine_lockstep fast arch runs`: the self-tests and 20 random programs (seeds 1 to 20) run by
#      each path lift_run takes (run, runStats, logRun) on both engines: the same end, counters that
#      add up to the steps, the same commit log;
#   5. the engine generated (milestone G3: Fast_Engine's decoder, then the functions generated from the ISem terms,
#      else the slow path) against arch and fast: `engine_lockstep generated arch selftest` (the directed
#      programs, step by step), `engine_lockstep generated fast random count:20` (20 random programs, step
#      by step against Fast_Engine), `engine_lockstep generated arch runs count:5` (whole runs by each path lift_run
#      takes, on both engines);
#   6. the engine fast+cache (milestone M5b's cached: Fast_Engine with a decode cache) against arch and fast:
#      `engine_lockstep fast+cache arch selftest` and `fast+cache fast random count:20` (step by step: each
#      step is a run of one step, so a fresh cache and its fill), `engine_lockstep fast+cache arch
#      runs count:5` and `fast+cache fast runs count:20` (whole runs: the cache's hits, fills, invalidations and
#      drops, by each path lift_run takes), and `engine_lockstep fast+cache arch smc` (whole runs of four
#      self-modifying programs: an instruction rewritten by SW, SH, SB, and by a SW from another page,
#      after it ran; each program checks its own result), with `fast arch smc` as the reference;
#   7. the engine fast+block (milestone M5c's block: basic blocks over the decode cache) against arch,
#      fast and fast+cache: `engine_lockstep fast+block arch selftest` and `fast+block fast random count:20` (step by step:
#      each step is a run of one step, a budget of 0, so `fast+cache`'s step), `engine_lockstep fast+block
#      arch runs count:5`, `fast+block fast runs count:20` and `fast+block fast+cache runs count:20` (whole runs: runs of
#      blocks, chaining through branches and jumps, the interrupt budget (the timer self-test takes its
#      interrupt in a spin loop), stores, by each path lift_run takes), and `engine_lockstep fast+block
#      arch smc` (the self-modifying programs as whole runs, among them two whose rewriting store runs
#      inside a block: one rewrites the loop's first instruction, one the instruction right after it);
#   8. the engine generated+cache (G4: the cache dispatch over the generated arms) against arch, fast and
#      generated: `engine_lockstep generated+cache arch selftest`, `generated+cache fast random count:20`,
#      `generated+cache arch runs count:5`, `generated+cache generated runs count:20` and
#      `generated+cache arch smc` (the self-modifying programs);
#   9. the engine generated+block (G4: the block dispatch over the generated arms) against arch, fast,
#      generated and generated+cache: `engine_lockstep generated+block arch selftest`, `generated+block fast
#      random count:20`, `generated+block arch runs count:5`, `generated+block generated runs count:20`,
#      `generated+block generated+cache runs count:20` and `generated+block arch smc`;
#  10. the knob words (G4): `cache` selects fast+cache, `block` fast+block, `generated+cache+block`
#      generated+block (a later word overrides), each printed by its canonical name;
#  11. checkpoints (milestone M6, `lift-ckpt v1`): `engine_lockstep fast+block generated ckpt count:5` and
#      `generated+cache fast ckpt count:5`: each self-test and random program cut after 1, half and all but
#      one of its steps, saved by the first engine, restored and run on by the second, ends as the whole
#      run; saved again, the same bytes; one byte short, refused; `arch fast ckpt` is refused (no
#      checkpoints for arch);
#  12. the selector: `lift_run <file> engine:nope` and `engine_lockstep nope arch selftest` exit 2
#      and name the engines there are, before reading any file; so do the removed aliases `cached` and
#      `gen` (`lift_run <file> engine:cached`, `engine_lockstep gen arch selftest`).
# Prints `PASS engine_lockstep: ...` (exit 0), else one FAIL line per part that failed (exit 1).
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../../../.." && pwd)"
SR="$(cd "$HERE/.." && pwd)"
L="$ROOT/formal/lean"
OUT="${1:?usage: engine_lockstep_test.sh OUT_DIR}"
NATROOT="${NATROOT:-$OUT/natroot}"
mkdir -p "$OUT"
(cd "$L" && NO_DEFAULT_ROOTS=1 ROOT="$NATROOT" bash Futamura_Projection_Scripts/build-opt.sh \
  "$SR/sim/lift_run.lean" "$SR/tests/fast_lockstep.lean" "$SR/tests/engine_lockstep.lean") > "$OUT/build.log" 2>&1 \
  || { echo "FAIL engine_lockstep: build-opt.sh (log $OUT/build.log)"; exit 1; }
bash "$ROOT/pass/lean/tools/tests/check_fresh.sh" "$ROOT" "$NATROOT/nat" lift_run fast_lockstep engine_lockstep \
  || { echo "FAIL engine_lockstep: the natives are not builds of the current sources"; exit 1; }
X="$NATROOT/nat/engine_lockstep"
bad=0
part() { # <name> <pattern of the PASS line> <args...>
  local name=$1 pat=$2 rc; shift 2
  "$X" "$@" > "$OUT/$name.txt" 2>&1; rc=$?
  if [[ $rc -ne 0 ]] || ! grep -qE "$pat" "$OUT/$name.txt"; then
    echo "FAIL engine_lockstep: $name (exit $rc; $OUT/$name.txt: $(grep -m1 -E 'FAIL|DIFF|MISSED' "$OUT/$name.txt"))"
    bad=1
  else
    grep -E "$pat" "$OUT/$name.txt"
  fi
}
part control_fast_arch '^PASS engine_lockstep_control: fast against arch: ' fast arch control
part control_arch_fast '^PASS engine_lockstep_control: arch against fast: ' arch fast control
part selftest_arch_fast '^PASS engine_lockstep_selftest: arch against fast: ' arch fast selftest
part runs_fast_arch '^PASS engine_lockstep_runs: fast against arch: ' fast arch runs count:20 steps:2000 seed:1 body:1000
# generated (G3) against arch and fast
part selftest_generated_arch '^PASS engine_lockstep_selftest: generated against arch: ' generated arch selftest
part random_generated_fast '^PASS engine_lockstep_random: generated against fast: ' generated fast random count:20 steps:2000 seed:1 body:1000
part runs_generated_arch '^PASS engine_lockstep_runs: generated against arch: ' generated arch runs count:5 steps:2000 seed:1 body:1000
# fast+cache (M5b's cached) against arch and fast; the self-modifying programs on it and on fast
part selftest_cached_arch '^PASS engine_lockstep_selftest: fast\+cache against arch: ' fast+cache arch selftest
part random_cached_fast '^PASS engine_lockstep_random: fast\+cache against fast: ' fast+cache fast random count:20 steps:2000 seed:1 body:1000
part runs_cached_arch '^PASS engine_lockstep_runs: fast\+cache against arch: ' fast+cache arch runs count:5 steps:2000 seed:1 body:1000
part runs_cached_fast '^PASS engine_lockstep_runs: fast\+cache against fast: ' fast+cache fast runs count:20 steps:2000 seed:1 body:1000
part smc_cached_arch '^PASS engine_lockstep_smc: fast\+cache against arch: ' fast+cache arch smc
part smc_fast_arch '^PASS engine_lockstep_smc: fast against arch: ' fast arch smc
# fast+block (M5c's block) against arch, fast and fast+cache; the self-modifying programs on it
part selftest_block_arch '^PASS engine_lockstep_selftest: fast\+block against arch: ' fast+block arch selftest
part random_block_fast '^PASS engine_lockstep_random: fast\+block against fast: ' fast+block fast random count:20 steps:2000 seed:1 body:1000
part runs_block_arch '^PASS engine_lockstep_runs: fast\+block against arch: ' fast+block arch runs count:5 steps:2000 seed:1 body:1000
part runs_block_fast '^PASS engine_lockstep_runs: fast\+block against fast: ' fast+block fast runs count:20 steps:2000 seed:1 body:1000
part runs_block_cached '^PASS engine_lockstep_runs: fast\+block against fast\+cache: ' fast+block fast+cache runs count:20 steps:2000 seed:1 body:1000
part smc_block_arch '^PASS engine_lockstep_smc: fast\+block against arch: ' fast+block arch smc

# generated+cache (G4: the cache dispatch over the generated arms) against arch, fast and generated; the
# self-modifying programs on it
part selftest_gencache_arch '^PASS engine_lockstep_selftest: generated\+cache against arch: ' generated+cache arch selftest
part random_gencache_fast '^PASS engine_lockstep_random: generated\+cache against fast: ' generated+cache fast random count:20 steps:2000 seed:1 body:1000
part runs_gencache_arch '^PASS engine_lockstep_runs: generated\+cache against arch: ' generated+cache arch runs count:5 steps:2000 seed:1 body:1000
part runs_gencache_generated '^PASS engine_lockstep_runs: generated\+cache against generated: ' generated+cache generated runs count:20 steps:2000 seed:1 body:1000
part smc_gencache_arch '^PASS engine_lockstep_smc: generated\+cache against arch: ' generated+cache arch smc

# generated+block (G4: the block dispatch over the generated arms) against arch, fast, generated and
# generated+cache; the self-modifying programs on it
part selftest_genblock_arch '^PASS engine_lockstep_selftest: generated\+block against arch: ' generated+block arch selftest
part random_genblock_fast '^PASS engine_lockstep_random: generated\+block against fast: ' generated+block fast random count:20 steps:2000 seed:1 body:1000
part runs_genblock_arch '^PASS engine_lockstep_runs: generated\+block against arch: ' generated+block arch runs count:5 steps:2000 seed:1 body:1000
part runs_genblock_generated '^PASS engine_lockstep_runs: generated\+block against generated: ' generated+block generated runs count:20 steps:2000 seed:1 body:1000
part runs_genblock_gencache '^PASS engine_lockstep_runs: generated\+block against generated\+cache: ' generated+block generated+cache runs count:20 steps:2000 seed:1 body:1000
part smc_genblock_arch '^PASS engine_lockstep_smc: generated\+block against arch: ' generated+block arch smc

# the knob words select the engines by their canonical names (G4): `cache` is fast+cache, `block` is
# fast+block, and a later knob word overrides
part knob_cache '^PASS engine_lockstep_selftest: fast\+cache against arch: ' cache arch selftest
part knob_block '^PASS engine_lockstep_selftest: fast\+block against arch: ' block arch selftest
part knobs_override '^PASS engine_lockstep_selftest: generated\+block against fast: ' generated+cache+block fast+step selftest

# checkpoints (M6): cut, saved by one engine, restored and run on by another; arch has none
part ckpt_block_generated '^PASS engine_lockstep_ckpt: fast\+block against generated: ' fast+block generated ckpt count:5 steps:2000 seed:1 body:1000
part ckpt_gencache_fast '^PASS engine_lockstep_ckpt: generated\+cache against fast: ' generated+cache fast ckpt count:5 steps:2000 seed:1 body:1000
"$X" arch fast ckpt count:0 > "$OUT/ckpt_arch.txt" 2>&1; rc=$?
if [[ $rc -ne 1 ]] || ! grep -q 'REFUSED: arch or fast has no checkpoints' "$OUT/ckpt_arch.txt"; then
  echo "FAIL engine_lockstep: engine_lockstep arch fast ckpt was not refused (exit $rc; $OUT/ckpt_arch.txt)"; bad=1
fi

# the selector refuses an unknown engine (exit 2, naming the engines) before it reads the file; the removed
# aliases `cached` and `gen` are unknown engines
for w in nope cached gen; do
  want="unknown engine $w (engines: fast, arch, generated, fast+cache, generated+cache, fast+block, generated+block)"
  "$NATROOT/nat/lift_run" "$OUT/no_such.elf" "engine:$w" > "$OUT/select_lift_run_$w.txt" 2>&1; rc=$?
  if [[ $rc -ne 2 ]] || ! grep -qxF "$want" "$OUT/select_lift_run_$w.txt"; then
    echo "FAIL engine_lockstep: lift_run engine:$w (exit $rc; $OUT/select_lift_run_$w.txt)"; bad=1
  fi
  "$X" "$w" arch selftest > "$OUT/select_engine_lockstep_$w.txt" 2>&1; rc=$?
  if [[ $rc -ne 2 ]] || ! grep -qxF "$want" "$OUT/select_engine_lockstep_$w.txt"; then
    echo "FAIL engine_lockstep: engine_lockstep $w (exit $rc; $OUT/select_engine_lockstep_$w.txt)"; bad=1
  fi
done
[[ $bad -eq 0 ]] || exit 1
echo "PASS engine_lockstep: the harness's control on both orders, the self-tests with arch under test, whole runs of 30 programs on both engines (run, runStats, logRun), generated against arch (self-tests, whole runs) and fast (20 random programs), fast+cache against arch (self-tests, whole runs, 6 self-modifying programs) and fast (20 random programs, whole runs of 30), fast+block against arch (self-tests, whole runs, 6 self-modifying programs), fast (20 random programs, whole runs of 30) and fast+cache (whole runs of 30), generated+cache against arch (self-tests, whole runs, 6 self-modifying programs), fast (20 random programs) and generated (whole runs of 30), generated+block against arch (self-tests, whole runs, 6 self-modifying programs), fast (20 random programs), generated and generated+cache (whole runs of 30), the knob words, checkpoints cut, saved and resumed across engines (fast+block to generated, generated+cache to fast; arch refused), and the selector's refusal of an unknown engine and of the removed aliases cached and gen (results in $OUT)"
