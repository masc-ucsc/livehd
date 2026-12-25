#!/usr/bin/env bash
# fast_lockstep_test.sh OUT_DIR: LIFT's simulator `Fast_Engine` against `RV32_Arch_Model`, step by step, with no Sail.
#   1. build-opt.sh builds the natives lift_run and fast_lockstep (NO_DEFAULT_ROOTS=1: only their own
#      modules; each links only its own import closure) into NATROOT (default OUT_DIR/natroot);
#      check_fresh.sh checks they are builds of the current sources;
#   2. `fast_lockstep control`: nine perturbations of Fast_Engine's state must each be reported in their field;
#   3. `fast_lockstep selftest`: the directed programs of Sail_Oracle/Programs.lean, the same at every step,
#      verdicts as expected;
#   4. `fast_lockstep random`: 100 random programs (seeds 1 to 100, 1000 body instructions each, at
#      most 2000 steps each), the same at every step;
#   5. the negative control: a mutant of Fast_Engine with the bodies of SLT and SLTU swapped
#      (LIFTRV32Sail/Fast_Engine/Step.lean, and every route module that comes after it in the import closure
#      of tests/fast_lockstep.lean, lean_modules.py's order, compiled into a separate olean folder),
#      run interpreted on 3 random programs, must differ from RV32_Arch_Model at an SLT or SLTU instruction in
#      every program.
# Needs formal/lean/.olean-dev (.build-proj.sh) for step 5. Prints `PASS fast_lockstep: ...` (exit 0),
# else one FAIL line per part that failed (exit 1).
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../../../.." && pwd)"
SR="$(cd "$HERE/.." && pwd)"
L="$ROOT/formal/lean"
OUT="${1:?usage: fast_lockstep_test.sh OUT_DIR}"
NATROOT="${NATROOT:-$OUT/natroot}"
mkdir -p "$OUT"
(cd "$L" && NO_DEFAULT_ROOTS=1 ROOT="$NATROOT" bash Futamura_Projection_Scripts/build-opt.sh \
  "$SR/sim/lift_run.lean" "$SR/tests/fast_lockstep.lean") > "$OUT/build.log" 2>&1 \
  || { echo "FAIL fast_lockstep: build-opt.sh (log $OUT/build.log)"; exit 1; }
bash "$ROOT/pass/lean/tools/tests/check_fresh.sh" "$ROOT" "$NATROOT/nat" lift_run fast_lockstep \
  || { echo "FAIL fast_lockstep: the natives are not builds of the current sources"; exit 1; }
X="$NATROOT/nat/fast_lockstep"
bad=0
part() { # <name> <pattern of the PASS line> <args...>
  local name=$1 pat=$2 rc; shift 2
  "$X" "$@" > "$OUT/$name.txt" 2>&1; rc=$?
  if [[ $rc -ne 0 ]] || ! grep -qE "$pat" "$OUT/$name.txt"; then
    echo "FAIL fast_lockstep: $name (exit $rc; $OUT/$name.txt: $(grep -m1 -E 'FAIL|DIFF|MISSED' "$OUT/$name.txt"))"
    bad=1
  else
    grep -E "$pat" "$OUT/$name.txt"
  fi
}
part control '^PASS fast_lockstep_control: ' control
part selftest '^PASS fast_lockstep_selftest: ' selftest
part random '^PASS fast_lockstep_random: ' random count:100 steps:2000 seed:1 body:1000

# the negative control: SLT and SLTU swapped in Fast_Engine
mutant() {
  local M="$OUT/mutant" f n=0 caught=0
  # Fast_Engine/Step and every route module after it in the harness's import closure (dependency order):
  # each one that imports Step, directly or not, is rebuilt on the mutant
  local mods
  mods=$(cd "$L" && python3 Futamura_Projection_Scripts/lean_modules.py "$SR/tests/fast_lockstep.lean" \
    | sed -n '/^LIFTRV32Sail\/Fast_Engine\/Step$/,$p' | sed -n 's|^LIFTRV32Sail/||p') || return 1
  [[ "$(head -1 <<< "$mods")" == Fast_Engine/Step ]] || { echo "Fast_Engine/Step is not in the harness's imports (update this test)"; return 1; }
  rm -rf "$M"; mkdir -p "$M/src/LIFTRV32Sail" "$M/olean"
  for f in $mods; do mkdir -p "$(dirname "$M/src/LIFTRV32Sail/$f.lean")"; cp "$SR/LIFTRV32Sail/$f.lean" "$M/src/LIFTRV32Sail/$f.lean"; done
  local slt='    | .slt rd a b => r (if slt32 (rget x a) (rget x b) then 1 else 0) rd'
  local sltu='    | .sltu rd a b => r (if rget x a < rget x b then 1 else 0) rd'
  [[ $(grep -cxF "$slt" "$M/src/LIFTRV32Sail/Fast_Engine/Step.lean") == 1 && \
     $(grep -cxF "$sltu" "$M/src/LIFTRV32Sail/Fast_Engine/Step.lean") == 1 ]] \
    || { echo "the SLT and SLTU lines of Fast_Engine/Step.lean are not found (update this test)"; return 1; }
  awk -v a="$slt" -v b="$sltu" '
    $0 == a { print "    | .slt rd a b => r (if rget x a < rget x b then 1 else 0) rd"; next }
    $0 == b { print "    | .sltu rd a b => r (if slt32 (rget x a) (rget x b) then 1 else 0) rd"; next }
    { print }' "$SR/LIFTRV32Sail/Fast_Engine/Step.lean" > "$M/src/LIFTRV32Sail/Fast_Engine/Step.lean"
  diff "$SR/LIFTRV32Sail/Fast_Engine/Step.lean" "$M/src/LIFTRV32Sail/Fast_Engine/Step.lean" > "$M/mutation.diff" \
    && { echo "the mutation changed nothing"; return 1; }
  # Lean takes a package's modules from the first search-path folder that holds the package: the
  # mutant folder gets all of LIFTRV32Sail (links to .olean-dev's), with the modules above rebuilt
  cp -as "$L/.olean-dev/LIFTRV32Sail" "$M/olean/" || return 1
  for f in $mods; do
    rm -f "$M/olean/LIFTRV32Sail/$f.olean" "$M/olean/LIFTRV32Sail/$f.ilean"
    # from formal/lean, so elan takes its pinned toolchain (lean-toolchain), not the user's default
    (cd "$L" && LEAN_PATH="$M/olean:$L/.olean-dev" lean -R "$M/src" -o "$M/olean/LIFTRV32Sail/$f.olean" \
      "$M/src/LIFTRV32Sail/$f.lean") > "$M/build_${f//\//_}.log" 2>&1 || { echo "mutant $f does not build"; return 1; }
  done
  (cd "$L" && LEAN_PATH="$M/olean:$L/.olean-dev" lean --run "$SR/tests/fast_lockstep.lean" \
    random count:3 steps:2000 seed:1 body:1000) > "$M/run.txt" 2>&1
  while read -r line; do
    n=$((n + 1))
    local w=$(( $(sed -E 's/.* insn=(0x[0-9a-f]+).*/\1/' <<< "$line") ))
    # an OP word (0x33) with funct7 0 and funct3 2 (SLT) or 3 (SLTU)
    if (( (w & 0x7f) == 0x33 && (w >> 25) == 0 && ((w >> 12) & 7) >= 2 && ((w >> 12) & 7) <= 3 )); then
      caught=$((caught + 1))
    fi
  done < <(grep -E '^random seed=[0-9]+ DIFF step=' "$M/run.txt")
  echo "mutant: $caught of 3 programs differ at an SLT or SLTU instruction ($M/run.txt)"
  [[ $n -eq 3 && $caught -eq 3 ]]
}
if mutant > "$OUT/mutant.txt" 2>&1; then
  tail -1 "$OUT/mutant.txt"
else
  echo "FAIL fast_lockstep: mutant ($(tail -1 "$OUT/mutant.txt"))"
  bad=1
fi
[[ $bad -eq 0 ]] || exit 1
echo "PASS fast_lockstep: the control, the self-tests, 100 random programs, and the SLT/SLTU mutant caught (results in $OUT)"
