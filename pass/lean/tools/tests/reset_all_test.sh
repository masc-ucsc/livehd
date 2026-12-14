#!/usr/bin/env bash
set -euo pipefail
# reset_all_test.sh: a reset cycle returns every flop to its reset value (Check.ResetAll, for a
# reset in the middle of a transaction) on a toy. Needs no lhd: the certificates are lhd's
# exports, committed in fixtures/reset_all_test/ (rstA.sv, rstB.sv are their sources; RstALit.lean,
# RstBLit.lean their Lean literals, cert_module.py's output).
#
#   rstA   every flop resets asynchronously, active low, on rst_ni (input 2); k resets to 5; lhd
#          drives the reset pins by a 1-bit sign extension of rst_ni (a node, not the input itself)
#   rstB   the negative control: flop d has no reset
#   rstC   the counter c resets (to 0), the word m (flop 1) has no reset: a storage word
#
#   ResetAllTest.lean builds: resetAllB rstA 2 decided in the kernel, resetAll_next applied to it (the
#     next state after a cycle with rst_ni 0 is the reset state, for every state, input and edge),
#     axioms the standard three; its #guards: resetAllB refuses rstA on another input and rstB on
#     rst_ni, rstA's reset state is not all-zero (resetZeroB false) and is [0, 5, 0]
#   a mutated copy whose guard claims rstB passes fails to build (the guards are live)
#   ResetAllTest.lean also builds resetFreeB rstC 2 [1] decided and reset_next_startIn applied (after a
#     reset cycle rstC is at a start of its power-on state with m free); its #guards: rstC refused by
#     resetAllB, by resetFreeB with m not free, and on another input
#   sym_refmap refmap ... init:reset (the power-on state with the flops without a reset free):
#     rstCm (m starts free, an `eq` conjunct read from the start template) PROVED, its F1 file on the
#     literals (RefMapCheckedOnS, `free := [1]`) builds and a use of `.passes` on a start builds;
#     rstCm0 (the map claims m starts at 0) PROVED with init:reset_zero (m at the certificate's value
#     0) and COUNTEREXAMPLE (base) with init:reset; rstCi0 (an invariant claims m is 0) NOT INDUCTIVE
#     with init:reset_zero and COUNTEREXAMPLE (invariant base) with init:reset; the old spelling
#     init:reset_free refused (exit 2, naming init:reset)
#   sym_refmap refmap ... init:reset and init:reset_zero on rstA (no flop without a reset, so both
#     start from the one state initStateOf): rstA refines rstAS (its registers as one channel);
#     rstAk0 (k starts at 0) is PROVED from the all-zero state and fails its base from the power-on
#     state, rstAk5 (k starts at 5) the reverse; rstAk5's F1 file with init:reset_zero on the
#     literals (`s0 := initStateOf DI`, RefMapChecked) builds
#   sym_verify ... init:reset: accepted on rstA (every flop has a reset): k_o is nonzero at cycle 0
#     from the power-on state (k = 5) and zero from the all-zero state; refused on rstC, naming m;
#     with init:reset_zero on rstC, m_o is zero at cycle 0
#
# Runs against formal/lean/.olean-dev (formal/lean/.build-proj.sh). OUT: the work folder.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"
OUT="${OUT:-$ROOT/generated/master_port/reset_all_test}"
FX="$SCRIPT_DIR/fixtures/reset_all_test"
bash "$SCRIPT_DIR/check_fresh.sh" "$ROOT" || exit 1
rm -rf -- "$OUT"
mkdir -p "$OUT/olean" "$OUT/src" "$OUT/thm"

lean_in() { # <lean args...>: against .olean-dev and $OUT/olean
  (cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev:$OUT/olean" lean "$@")
}
for m in RstALit RstBLit RstCLit RstCSLit; do
  lean_in -R "$FX" -o "$OUT/olean/$m.olean" "$FX/$m.lean" > "$OUT/$m.out" 2>&1 \
    || { tail -5 "$OUT/$m.out"; echo "FAIL: $m.lean"; exit 1; }
done
lean_in -R "$FX" "$FX/ResetAllTest.lean" > "$OUT/ResetAllTest.out" 2>&1 \
  || { tail -12 "$OUT/ResetAllTest.out"; echo "FAIL: ResetAllTest.lean does not build"; exit 1; }
ax=$(tr '\n' ' ' < "$OUT/ResetAllTest.out" | grep -o "'rstA_next' depends on axioms: \[[^]]*\]" | sed 's/.*\[//; s/\]//' \
  | tr ',' '\n' | sed 's/^ *//' | LC_ALL=C sort | tr '\n' ' ')
[[ "$ax" == "Classical.choice Quot.sound propext " ]] || { echo "FAIL: rstA_next's axioms: '$ax'"; exit 1; }
echo "ok: ResetAllTest.lean: resetAllB rstA decided, resetAll_next applied; axioms standard; the guards hold"
# the negative control of the guards themselves: a copy claiming that rstB resets everything fails
sed 's/#guard resetAllB rstB_designCert 2 == false/#guard resetAllB rstB_designCert 2 == true/' "$FX/ResetAllTest.lean" > "$OUT/src/ResetAllTestBad.lean"
if lean_in -R "$FX" "$OUT/src/ResetAllTestBad.lean" > "$OUT/ResetAllTestBad.out" 2>&1; then
  echo "FAIL: the mutated guard (rstB accepted) built"; exit 1
fi
grep -q "did not evaluate to" "$OUT/ResetAllTestBad.out" || { tail -5 "$OUT/ResetAllTestBad.out"; echo "FAIL: the mutant failed for another reason"; exit 1; }
echo "ok: the mutated guard (rstB accepted) fails to build"
# sym_refmap from the power-on state (init:reset, init:reset_zero)
cp "$FX"/*.dcert "$FX"/*_io.json "$FX"/*.refmap "$OUT/"
lean_in -R "$FX" -o "$OUT/olean/RstASLit.olean" "$FX/RstASLit.lean" > "$OUT/RstASLit.out" 2>&1 \
  || { tail -5 "$OUT/RstASLit.out"; echo "FAIL: RstASLit.lean"; exit 1; }
N=0
run1() { # <expect> <refmap> args...: the last RESULT starts with <expect>
  local expect=$1 rm=$2; shift 2
  local log="$OUT/run_$(( ++N )).log"
  lean_in --run "$ROOT/pass/lean/tools/proof/sym_refmap.lean" refmap "$OUT/$rm.refmap" "$@" "work:$OUT/work_$N" > "$log" 2>&1 || true
  grep -q "RESULT: $expect" "$log" || { tail -4 "$log"; echo "FAIL: $rm $* -- expected '$expect'"; exit 1; }
  echo "ok: $rm $* -> $expect"
}
run1 "REFINEMENT PROVED" rstAk0
run1 "COUNTEREXAMPLE (base)" rstAk0 init:reset
run1 "COUNTEREXAMPLE (base)" rstAk0 init:reset_zero
run1 "COUNTEREXAMPLE (base)" rstAk5
run1 "REFINEMENT PROVED" rstAk5 init:reset
grep -q "start: the power-on state with the flops without a reset free (init:reset): \[\]" "$OUT/run_$N.log" \
  || { echo "FAIL: rstA's free flops are not []"; exit 1; }
run1 "REFINEMENT PROVED" rstAk5 init:reset_zero emit:f1:"$OUT/thm/RstAk5.lean" lit litI:RstALit=rstA_designCert litS:RstASLit=rstAS_designCert
grep -q "def s0 : StateM := Projection.HwMem.initStateOf DI" "$OUT/thm/RstAk5.lean" || { echo "FAIL: the F1 file's start is not initStateOf"; exit 1; }
grep -q "axiom checked : RefMapChecked 20000 200 20000 200 DI DS spec s0" "$OUT/thm/RstAk5.lean" || { echo "FAIL: the F1 file's statement is not RefMapChecked from s0"; exit 1; }
lean_in -R "$OUT/thm" "$OUT/thm/RstAk5.lean" > "$OUT/RstAk5.out" 2>&1 \
  || { tail -8 "$OUT/RstAk5.out"; echo "FAIL: RstAk5.lean does not build"; exit 1; }
echo "ok: init:reset and init:reset_zero on rstA: the verdicts from the power-on state, both ways; the F1 file (s0 := initStateOf DI) builds"
# a start with free flops (init:reset): rstC's word m has no reset
cp "$FX"/*.inv "$OUT/"
run1 "REFINEMENT PROVED" rstCm init:reset emit:f1:"$OUT/thm/RstCm.lean" lit litI:RstCLit=rstC_designCert litS:RstCSLit=rstCS_designCert
grep -q "axiom checked : RefMapCheckedOnS (.fp 20000 200) (.fp 20000 200) DI DS spec s0 free" "$OUT/thm/RstCm.lean" || { echo "FAIL: the F1 file's statement is not RefMapCheckedOnS"; exit 1; }
grep -q "def free : List Nat := \[1\]" "$OUT/thm/RstCm.lean" || { echo "FAIL: the F1 file's free flops are not [1]"; exit 1; }
lean_in -R "$OUT/thm" -o "$OUT/olean/RstCm.olean" "$OUT/thm/RstCm.lean" > "$OUT/RstCm.out" 2>&1 \
  || { tail -8 "$OUT/RstCm.out"; echo "FAIL: RstCm.lean does not build"; exit 1; }
cat > "$OUT/thm/RstCmUse.lean" <<'LEAN'
import RstCm
open HDLProof.Check
/-- The verdict covers every start of the power-on state with `m` free. -/
theorem rstCm_any {s0 : Projection.StateM}
    (h : HDLProof.Sym.StartIn RefMapF1.RstCm.s0 RefMapF1.RstCm.free s0) :
    RefMapPasses RefMapF1.RstCm.DI RefMapF1.RstCm.DS RefMapF1.RstCm.spec s0 :=
  RefMapF1.RstCm.checked.passes h
#print axioms rstCm_any
LEAN
lean_in -R "$OUT/thm" "$OUT/thm/RstCmUse.lean" > "$OUT/RstCmUse.out" 2>&1 \
  || { tail -8 "$OUT/RstCmUse.out"; echo "FAIL: RstCmUse.lean does not build"; exit 1; }
ax=$(tr '\n' ' ' < "$OUT/RstCmUse.out" | grep -o "'rstCm_any' depends on axioms: \[[^]]*\]" | sed 's/.*\[//; s/\]//' \
  | tr ',' '\n' | sed 's/^ *//' | LC_ALL=C sort | tr '\n' ' ')
[[ "$ax" == "Classical.choice Quot.sound RefMapF1.RstCm.checked propext " ]] || { echo "FAIL: rstCm_any's axioms: '$ax'"; exit 1; }
echo "ok: init:reset: rstCm's F1 file (RefMapCheckedOnS, free [1]) builds; .passes on any start, axioms the standard three and the verdict"
run1 "REFINEMENT PROVED" rstCm0 init:reset_zero
run1 "COUNTEREXAMPLE (base)" rstCm0 init:reset
run1 "NOT INDUCTIVE (invariant)" rstCi0 init:reset_zero
run1 "COUNTEREXAMPLE (invariant base)" rstCi0 init:reset
echo "ok: init:reset leaves m free: the map's and the invariant's claims about m's start fail from it and hold from init:reset_zero (m at 0)"
# the old spelling is refused, naming the new one
log="$OUT/run_reset_free.log"; rc=0
lean_in --run "$ROOT/pass/lean/tools/proof/sym_refmap.lean" refmap "$OUT/rstCm.refmap" init:reset_free "work:$OUT/work_rf" > "$log" 2>&1 || rc=$?
[[ $rc == 2 ]] && grep -q "init:reset_free is now init:reset" "$log" && ! grep -q "RESULT:" "$log" \
  || { tail -4 "$log"; echo "FAIL: init:reset_free: exit $rc, expected 2 naming init:reset"; exit 1; }
echo "ok: init:reset_free -> exit 2, naming init:reset"
# sym_verify: init:reset only where every flop has a reset (its k-induction checks from one state)
sv1() { # <exit> <expect> args...: sym_verify's exit code and a line of its output
  local want=$1 expect=$2; shift 2
  local log="$OUT/sv_$(( ++N )).log" rc=0
  lean_in --run "$ROOT/pass/lean/tools/proof/sym_verify.lean" "$@" "work:$OUT/svw_$N" > "$log" 2>&1 || rc=$?
  [[ $rc == "$want" ]] && grep -qF "$expect" "$log" || { tail -4 "$log"; echo "FAIL: sym_verify $* -- expected exit $want and '$expect', got exit $rc"; exit 1; }
  echo "ok: sym_verify $* -> exit $rc"
}
sv1 8 "NO COUNTEREXAMPLE UP TO k = 1" "$OUT/rstA.dcert" k_o k:1 base init:reset in:rst_ni=1
grep -qF "initial state power-on (every flop has a reset" "$OUT/sv_$N.log" || { echo "FAIL: rstA's init:reset start is not named"; exit 1; }
sv1 1 "COUNTEREXAMPLE (base, replayed)" "$OUT/rstA.dcert" k_o k:1 base in:rst_ni=1
sv1 4 "RESULT: REFUSED (init:reset leaves the flops without a reset free" "$OUT/rstC.dcert" '!m_o' k:1 base init:reset in:rst_ni=1
grep -qF "1 flop(s) without a reset: [m]" "$OUT/sv_$N.log" || { echo "FAIL: the refusal does not name m"; exit 1; }
sv1 8 "NO COUNTEREXAMPLE UP TO k = 1" "$OUT/rstC.dcert" '!m_o' k:1 base init:reset_zero in:rst_ni=1
echo "ok: sym_verify: init:reset on rstA (every flop has a reset), refused on rstC naming m; init:reset_zero gives m = 0"
echo "PASS reset_all_test: a reset cycle gives the reset state (resetAll_next) on the toy; rstB and another input refused; init:reset and init:reset_zero verdicts; flops without a reset free (resetFreeB, init:reset); sym_verify's init:reset and init:reset_zero"
