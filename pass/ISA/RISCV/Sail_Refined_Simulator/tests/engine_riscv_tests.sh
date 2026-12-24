#!/usr/bin/env bash
# engine_riscv_tests.sh OUT_DIR: LIFT's engine `arch` (RV32_Arch_Model itself, run as lift_run's engine) on every
# riscv-tests program of oracle_riscv_tests.tsv ($RISCV_TESTS/<test>, riscv-tests' build/isa).
#   1. `lift_run <test> engine:arch stats`: the verdict, steps and minstret of oracle_riscv_tests.tsv
#      (those of Sail's model), and the counter arch=<steps>, on every test; rv32uc-p-rvc and
#      rv32mi-p-ma_fetch run compressed instructions, which RV32_Arch_Model runs since milestone M4's C slice
#      (before, they stopped UNSUPPORTED there);
#   2. `lift_run <test> engine:arch log:commits:<file>` against `engine:fast`'s: the same text;
#   3. `engine_lockstep arch fast <test>`: arch and fast the same at every step, the harness the
#      other way round from fast_riscv_tests.sh (arch under test);
#   4. the engine generated (milestone G3): `lift_run <test> engine:generated stats` gives the same verdict, steps
#      and minstret as 1, its commit log equals engine:fast's, and `engine_lockstep generated fast <test>`
#      is the same at every step;
#   5. the engine fast+cache (milestone M5b's cached: Fast_Engine with a decode cache): `lift_run <test> engine:fast+cache stats`
#      gives the same verdict, steps and minstret as 1 and the same slow-path count as engine:fast's
#      (a whole run: the cache's hits, fills, store invalidations and drops), its commit log equals
#      engine:fast's, and `engine_lockstep fast+cache fast <test>` is the same at every step;
#   6. the engine block (milestone M5c: basic blocks over cache's decode cache): `lift_run <test>
#      engine:block stats` gives the same verdict, steps and minstret as 1 and the same slow-path count
#      as engine:fast's (a whole run: runs of blocks, their budgets, chaining, in-block store
#      invalidation, then `fast+cache`'s step), its commit log equals engine:fast's, and `engine_lockstep
#      block fast <test>` is the same at every step (each step a run of one step: `fast+cache`'s step);
#   7. the knob settings generated+cache and generated+block (milestone G4: the cache and block dispatch
#      over the generated instruction code): each as 5 and 6, against engine:fast's run, slow-path
#      count and commit log, and `engine_lockstep <setting> fast <test>` the same at every step;
#   8. checkpoints (milestone M6, `lift-ckpt v1`): `lift_run <test> engine:fast+block max:<half the steps>
#      ckpt-out:<file>`, then `lift_run <test> engine:generated ckpt-in:<file>`: the resumed run gives the
#      table's verdict and minstret, and the two runs' steps add up to the table's.
# Needs NATROOT/nat/{lift_run,engine_lockstep} (NATROOT default OUT_DIR/natroot;
# engine_lockstep_test.sh builds them). Prints `PASS engine_riscv_tests: ...` (exit 0) or one
# `FAIL ...` line per difference (exit 1).
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../../../.." && pwd)"
OUT="${1:?usage: engine_riscv_tests.sh OUT_DIR}"
NATROOT="${NATROOT:-$OUT/natroot}"
T="${RISCV_TESTS:?RISCV_TESTS (riscv-tests build/isa) is not set}"
X="$NATROOT/nat/lift_run"; Y="$NATROOT/nat/engine_lockstep"
for b in lift_run engine_lockstep; do
  [[ -x "$NATROOT/nat/$b" ]] || { echo "FAIL engine_riscv_tests: no $NATROOT/nat/$b (run engine_lockstep_test.sh first)"; exit 1; }
done
bash "$ROOT/pass/lean/tools/tests/check_fresh.sh" "$ROOT" "$NATROOT/nat" lift_run engine_lockstep \
  || { echo "FAIL engine_riscv_tests: the natives are not builds of the current sources"; exit 1; }
mkdir -p "$OUT/logs"
: > "$OUT/runs.txt"
n=0; bad=0; nsame=0; ngsame=0; ncsame=0; nbsame=0; ngcsame=0; ngbsame=0; nckpt=0
# dispatch_leg SETTING TAG COUNTER: the checks of 5 and 6 for one knob setting, on the current test
dispatch_leg() {
  local w=$1 tag=$2; local -n cnt=$3
  local l v s m slow
  l=$("$X" "$T/$test" "engine:$w" stats 2>&1 | tail -1)
  echo "$l" >> "$OUT/runs.txt"
  read -r v s m slow <<< "$(awk '{sub("steps=","",$3); sub("minstret=","",$4); print $2, $3, $4, $8}' <<< "$l")"
  if [[ "$v $s $m" != "$want" || "$slow" != "$fslow" || "$slow" != slow=* ]]; then
    echo "FAIL engine_riscv_tests: lift_run engine:$w $test: '$l', expected '$want' and engine:fast's $fslow"
    bad=$((bad + 1))
  fi
  "$X" "$T/$test" "engine:$w" "log:commits:$d.$tag" > /dev/null 2>&1
  if [[ ! -s "$d.$tag" ]] || ! cmp -s "$d.fast" "$d.$tag"; then
    echo "FAIL engine_riscv_tests: $test: the commit logs of engine:fast and engine:$w differ ($d.fast, $d.$tag)"
    bad=$((bad + 1))
  fi
  "$Y" "$w" fast "$T/$test" > "$OUT/$test.lockstep_$tag.txt" 2>&1
  l=$(head -1 "$OUT/$test.lockstep_$tag.txt")
  echo "$l" >> "$OUT/runs.txt"
  if [[ "$l" == "$test SAME steps=$steps verdict=$verdict minstret=$minstret "* ]]; then
    cnt=$((cnt + 1))
  else
    echo "FAIL engine_riscv_tests: engine_lockstep $w fast $test: '$l'"
    sed -n '2,12p' "$OUT/$test.lockstep_$tag.txt"
    bad=$((bad + 1))
  fi
}
while IFS=$'\t' read -r test verdict steps minstret; do
  [[ -z "$test" || "$test" == \#* ]] && continue
  n=$((n + 1))
  if [[ ! -f "$T/$test" ]]; then echo "FAIL engine_riscv_tests: no $T/$test"; bad=$((bad + 1)); continue; fi
  line=$("$X" "$T/$test" engine:arch stats 2>&1 | tail -1)
  echo "$line" >> "$OUT/runs.txt"
  read -r gv gs gm ga <<< "$(awk '{sub("steps=","",$3); sub("minstret=","",$4); print $2, $3, $4, $7}' <<< "$line")"
  got="$gv $gs $gm"; want="$verdict $steps $minstret"
  if [[ "$got" != "$want" || "$ga" != "arch=$steps" ]]; then
    echo "FAIL engine_riscv_tests: lift_run engine:arch $test: '$line', expected '$want' and arch=$steps"
    bad=$((bad + 1))
  fi
  d="$OUT/logs/$test"
  "$X" "$T/$test" engine:fast "log:commits:$d.fast" > /dev/null 2>&1
  lf=$("$X" "$T/$test" engine:fast stats 2>&1 | tail -1)
  "$X" "$T/$test" engine:arch "log:commits:$d.arch" > /dev/null 2>&1
  if [[ ! -s "$d.fast" ]] || ! cmp -s "$d.fast" "$d.arch"; then
    echo "FAIL engine_riscv_tests: $test: the commit logs of engine:fast and engine:arch differ ($d.fast, $d.arch)"
    bad=$((bad + 1))
  fi
  "$Y" arch fast "$T/$test" > "$OUT/$test.lockstep.txt" 2>&1
  l2=$(head -1 "$OUT/$test.lockstep.txt")
  echo "$l2" >> "$OUT/runs.txt"
  if [[ "$l2" == "$test SAME steps=$steps verdict=$verdict minstret=$minstret "* ]]; then
    nsame=$((nsame + 1))
  else
    echo "FAIL engine_riscv_tests: engine_lockstep arch fast $test: '$l2'"
    sed -n '2,12p' "$OUT/$test.lockstep.txt"
    bad=$((bad + 1))
  fi
  # generated (G3): the same verdict, steps and minstret, fast's commit log, and generated = fast at every step
  lg=$("$X" "$T/$test" engine:generated stats 2>&1 | tail -1)
  echo "$lg" >> "$OUT/runs.txt"
  read -r hv hs hm <<< "$(awk '{sub("steps=","",$3); sub("minstret=","",$4); print $2, $3, $4}' <<< "$lg")"
  gotg="$hv $hs $hm"
  if [[ "$gotg" != "$want" ]]; then
    echo "FAIL engine_riscv_tests: lift_run engine:generated $test: '$lg', expected '$want'"
    bad=$((bad + 1))
  fi
  "$X" "$T/$test" engine:generated "log:commits:$d.generated" > /dev/null 2>&1
  if [[ ! -s "$d.generated" ]] || ! cmp -s "$d.fast" "$d.generated"; then
    echo "FAIL engine_riscv_tests: $test: the commit logs of engine:fast and engine:generated differ ($d.fast, $d.generated)"
    bad=$((bad + 1))
  fi
  "$Y" generated fast "$T/$test" > "$OUT/$test.lockstep_gen.txt" 2>&1
  l3=$(head -1 "$OUT/$test.lockstep_gen.txt")
  echo "$l3" >> "$OUT/runs.txt"
  if [[ "$l3" == "$test SAME steps=$steps verdict=$verdict minstret=$minstret "* ]]; then
    ngsame=$((ngsame + 1))
  else
    echo "FAIL engine_riscv_tests: engine_lockstep generated fast $test: '$l3'"
    sed -n '2,12p' "$OUT/$test.lockstep_gen.txt"
    bad=$((bad + 1))
  fi
  # fast+cache (M5b's cached): the same verdict, steps, minstret and slow-path count as fast, fast's commit
  # log, and fast+cache = fast at every step
  lc=$("$X" "$T/$test" engine:fast+cache stats 2>&1 | tail -1)
  echo "$lc" >> "$OUT/runs.txt"
  read -r cv cs cm cslow <<< "$(awk '{sub("steps=","",$3); sub("minstret=","",$4); print $2, $3, $4, $8}' <<< "$lc")"
  fslow=$(awk '{print $8}' <<< "$lf")
  if [[ "$cv $cs $cm" != "$want" || "$cslow" != "$fslow" || "$cslow" != slow=* ]]; then
    echo "FAIL engine_riscv_tests: lift_run engine:fast+cache $test: '$lc', expected '$want' and engine:fast's $fslow"
    bad=$((bad + 1))
  fi
  "$X" "$T/$test" engine:fast+cache "log:commits:$d.cached" > /dev/null 2>&1
  if [[ ! -s "$d.cached" ]] || ! cmp -s "$d.fast" "$d.cached"; then
    echo "FAIL engine_riscv_tests: $test: the commit logs of engine:fast and engine:fast+cache differ ($d.fast, $d.cached)"
    bad=$((bad + 1))
  fi
  "$Y" fast+cache fast "$T/$test" > "$OUT/$test.lockstep_cache.txt" 2>&1
  l4=$(head -1 "$OUT/$test.lockstep_cache.txt")
  echo "$l4" >> "$OUT/runs.txt"
  if [[ "$l4" == "$test SAME steps=$steps verdict=$verdict minstret=$minstret "* ]]; then
    ncsame=$((ncsame + 1))
  else
    echo "FAIL engine_riscv_tests: engine_lockstep fast+cache fast $test: '$l4'"
    sed -n '2,12p' "$OUT/$test.lockstep_cache.txt"
    bad=$((bad + 1))
  fi
  # block (M5c): the same verdict, steps, minstret and slow-path count as fast, fast's commit log, and
  # block = fast at every step
  lb=$("$X" "$T/$test" engine:block stats 2>&1 | tail -1)
  echo "$lb" >> "$OUT/runs.txt"
  read -r bv bs bm bslow <<< "$(awk '{sub("steps=","",$3); sub("minstret=","",$4); print $2, $3, $4, $8}' <<< "$lb")"
  if [[ "$bv $bs $bm" != "$want" || "$bslow" != "$fslow" || "$bslow" != slow=* ]]; then
    echo "FAIL engine_riscv_tests: lift_run engine:block $test: '$lb', expected '$want' and engine:fast's $fslow"
    bad=$((bad + 1))
  fi
  "$X" "$T/$test" engine:block "log:commits:$d.block" > /dev/null 2>&1
  if [[ ! -s "$d.block" ]] || ! cmp -s "$d.fast" "$d.block"; then
    echo "FAIL engine_riscv_tests: $test: the commit logs of engine:fast and engine:block differ ($d.fast, $d.block)"
    bad=$((bad + 1))
  fi
  "$Y" block fast "$T/$test" > "$OUT/$test.lockstep_block.txt" 2>&1
  l5=$(head -1 "$OUT/$test.lockstep_block.txt")
  echo "$l5" >> "$OUT/runs.txt"
  if [[ "$l5" == "$test SAME steps=$steps verdict=$verdict minstret=$minstret "* ]]; then
    nbsame=$((nbsame + 1))
  else
    echo "FAIL engine_riscv_tests: engine_lockstep block fast $test: '$l5'"
    sed -n '2,12p' "$OUT/$test.lockstep_block.txt"
    bad=$((bad + 1))
  fi
  # generated+cache and generated+block (G4)
  dispatch_leg generated+cache generated_cache ngcsame
  dispatch_leg generated+block generated_block ngbsame
  # checkpoints (M6): cut at half the steps on fast+block and saved; resumed on generated
  half=$((steps / 2))
  "$X" "$T/$test" engine:fast+block "max:$half" "ckpt-out:$d.ckpt" > "$d.ckpt_first.txt" 2>&1
  lk=$("$X" "$T/$test" engine:generated "ckpt-in:$d.ckpt" 2>&1 | tail -1)
  echo "$lk" >> "$OUT/runs.txt"
  read -r kv ks km <<< "$(awk '{sub("steps=","",$3); sub("minstret=","",$4); print $2, $3, $4}' <<< "$lk")"
  if [[ "$kv" == "$verdict" && "$km" == "$minstret" && "$ks" =~ ^[0-9]+$ && $((half + ks)) -eq $steps ]]; then
    nckpt=$((nckpt + 1))
  else
    echo "FAIL engine_riscv_tests: $test: cut at $half steps on fast+block, resumed on generated: '$lk', expected '$verdict' after $((steps - half)) steps, minstret $minstret ($d.ckpt_first.txt)"
    bad=$((bad + 1))
  fi
done < "$HERE/oracle_riscv_tests.tsv"
[[ $n -gt 0 && $bad -eq 0 ]] || { [[ $n -gt 0 ]] || echo "FAIL engine_riscv_tests: no test listed"; exit 1; }
echo "PASS engine_riscv_tests: $n tests: lift_run engine:arch gives the table's verdict, steps and minstret on all (rv32uc-p-rvc and rv32mi-p-ma_fetch run compressed instructions); its commit logs equal engine:fast's; arch and fast the same at every step to the end on $nsame; generated: the same verdicts, steps and minstret, commit logs equal to engine:fast's, and generated and fast the same at every step to the end on $ngsame; fast+cache: the same verdicts, steps, minstret and slow-path counts as engine:fast, commit logs equal to engine:fast's, and fast+cache and fast the same at every step to the end on $ncsame; block: the same verdicts, steps, minstret and slow-path counts as engine:fast, commit logs equal to engine:fast's, and block and fast the same at every step to the end on $nbsame; generated+cache and generated+block: the same verdicts, steps, minstret and slow-path counts as engine:fast, commit logs equal to engine:fast's, and the same as fast at every step to the end on $ngcsame and $ngbsame; checkpoints: cut at half the steps on fast+block and resumed on generated, the table's verdict, minstret and steps on $nckpt"
