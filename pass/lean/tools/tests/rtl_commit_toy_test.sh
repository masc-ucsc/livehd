#!/usr/bin/env bash
set -euo pipefail
# rtl_commit_toy_test.sh: LIFT's commit level (milestone M3c, instance B: `LIFT.Commit`) on a toy, with
# the existing refinement-map checker (proof/sym_refmap.lean). Needs no lhd: the certificates are
# committed in fixtures/commit_toy/ (toyC written by pass/ISA/Shared/commit_cert/toy_cp.py; toyI and
# toyM lhd's exports of the .sv files beside them).
#
#   toyC  the toy profile's commit spec (LIFT/CommitToy.lean: a 2-bit pc and register acc; INC, LD,
#         ST, HALT; the order in 2 bits): one channel, three events per instruction (fetch, mem, wb), nine
#         words each (LIFT/Commit.lean, `Obs.ints`: the order, mode, ixl, intr, the register read, halt
#         beside the pc, the access and the retirement)
#   toyI  a toy core with an RVFI-style port: on a cycle where `go` is high it runs the testbench's
#         instruction word and reports the commit record (with its order, mode, ixl, intr, the register
#         read and halt); other cycles are stalls
#   toyM  toyI's mutant: INC adds 2 when acc is 2
#
#   specfacts toyC   SPEC FACTS PROVED (exit 0), emitted as an F1 theorem file on the literal
#   refmap toyI      REFINEMENT PROVED (exit 0), emitted as an F1 theorem file on the literals: three
#                    slots per rvfi_valid cycle read the RVFI port (the observation map)
#   refmap toyM      NOT A REFINEMENT (step): [comm acc, obs c#2] (exit 1): the negative control
#   the two theorem files build, their guards tying each literal to its certificate file
#   Compose.lean     applies LIFT.CommitToy.rtl_streams (gated, kernel-only: C_toy proved equal to the
#                    toy profile's commit spec by evaluating it, the toy reference's refinement and
#                    environment proved) to the two verdicts: it builds, its axioms are the standard
#                    three and the two verdicts' `checked`; and #guards compute toyI's stream
#                    (interpretDesign, from its ports) on a program under two stall patterns: the toy
#                    reference's commit records, as C_toy's words, as the theorem says
#
# Runs against formal/lean/.olean-dev (formal/lean/.build-proj.sh). OUT: the work folder.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"
OUT="${OUT:-$ROOT/generated/master_port/rtl_commit_toy_test}"
FX="$SCRIPT_DIR/fixtures/commit_toy"
bash "$SCRIPT_DIR/check_fresh.sh" "$ROOT" || exit 1
rm -rf -- "$OUT"
mkdir -p "$OUT/thm" "$OUT/olean"
cp "$FX"/toy?.dcert "$FX"/toy?_io.json "$FX"/toy?.refmap "$FX"/toyC.specfacts "$OUT/"

lean_in() { # <lean args...>: against .olean-dev and $OUT/olean
  (cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev:$OUT/olean" lean "$@")
}
rc_of() {
  case "$1" in
    "SPEC FACTS PROVED"|"REFINEMENT PROVED") echo 0 ;;
    "NOT A REFINEMENT") echo 1 ;;
    *) echo x ;;
  esac
}
N=0
run1() { # <mode> <expect> <file> args...: the last RESULT is exactly <expect>, with its exit code
  local mode=$1 expect=$2 f=$3; shift 3
  local log="$OUT/run_$(( ++N )).log" rc got
  lean_in --run "$ROOT/pass/lean/tools/proof/sym_refmap.lean" "$mode" "$OUT/$f" "$@" \
    "work:$OUT/work_$N" > "$log" 2>&1 && rc=0 || rc=$?
  got=$(grep -o 'RESULT: [A-Z -]*' "$log" | tail -1 | sed 's/RESULT: //; s/[ -]*$//')
  if [[ "$got" != "$expect" || "$rc" != "$(rc_of "$expect")" ]]; then
    tail -6 "$log"; echo "FAIL: $mode $f $* -- expected '$expect' exit $(rc_of "$expect"), got '$got' exit $rc"; exit 1
  fi
  echo "ok: $mode $f -> $got (exit $rc)"
}

# toyI's literal (the certificate half of lhd's toyI_Lgraph.lean, cert_module.py)
lean_in -R "$FX" -o "$OUT/olean/ToyILit.olean" "$FX/ToyILit.lean" > "$OUT/lit.out" 2>&1 \
  || { tail -5 "$OUT/lit.out"; echo "FAIL: ToyILit.lean"; exit 1; }
LIT_S="litS:LIFT.CommitToyCert=LIFT.CommitToy.toyC_designCert"
run1 specfacts "SPEC FACTS PROVED" toyC.specfacts emit:f1:"$OUT/thm/SpecC.lean" lit "$LIT_S"
run1 refmap "REFINEMENT PROVED" toyI.refmap emit:f1:"$OUT/thm/ToyI.lean" lit litI:ToyILit=toyI_designCert "$LIT_S"
run1 refmap "NOT A REFINEMENT" toyM.refmap
grep -q 'NOT A REFINEMENT (step): \[comm acc, obs c#2\]' "$OUT/run_$N.log" \
  || { tail -4 "$OUT/run_$N.log"; echo "FAIL: toyM's check does not fail on comm acc and obs c#2"; exit 1; }

for m in SpecC ToyI; do
  lean_in -R "$OUT/thm" -o "$OUT/olean/$m.olean" "$OUT/thm/$m.lean" > "$OUT/$m.out" 2>&1 \
    || { tail -8 "$OUT/$m.out"; echo "FAIL: the theorem file $m.lean does not build"; exit 1; }
done
echo "ok: the theorem files build (the literals' guards pass)"

cat > "$OUT/thm/Compose.lean" <<'EOF'
import SpecC
import ToyI
import LIFT.CommitToyRTL
open HDLProof HDLProof.Check Compiler Projection Projection.MemProjection LIFT LIFT.Commit LIFT.CommitToy

/-- `LIFT.CommitToy.rtl_streams` on the two verdicts sym_refmap emitted: the toy profile's commit records
of a program image, as C_toy's words, and toyI's stream read from its RVFI port agree, on any inputs
of the map's widths on which toyI's reported words and load data are the image's memory's. -/
theorem toy_commit_streams {ins : Nat → RuntimeInput}
    (hins : ∀ n, (ins n).toList.map BV.width = RefMapF1.ToyI.spec.inv.inW) (img : HDLProof.Run.Image)
    (hED : ImplObeysR RefMapF1.ToyI.DI RefMapF1.ToyI.spec (StateM.denote RefMapF1.ToyI.s0) ins
      (envInts (ow := 2) memIf (memOf img))) :
    ∀ n m, Theory.PrefixAgree
      (Theory.Spec.chanOf 0 ((cref.trace (view.recs sem) (cref.start img none) n).map recInts).flatten)
      (implStreamR RefMapF1.ToyI.DI RefMapF1.ToyI.spec (StateM.denote RefMapF1.ToyI.s0) ins 0 m) :=
  rtl_streams RefMapF1.SpecC.checked ⟨rfl, rfl, rfl⟩ RefMapF1.ToyI.checked ⟨rfl, rfl, rfl⟩ rfl hins
    (fun _ _ _ => rfl) img hED

#print axioms toy_commit_streams

/-- A four-word program: INC, ST (address 1 := acc), LD (acc := the word at address acc), HALT. -/
def prog : BitVec 2 → BitVec 2 := fun k => if k = 0 then 0 else if k = 1 then 2 else if k = 2 then 1 else 3
/-- The toy reference from `prog`, `n` steps: its commit records (with their order) as C_toy's words. -/
def refWords (n : Nat) : List (List Int × List Int) :=
  Theory.Spec.chanOf 0 ((cref.trace (view.recs sem) (⟨true, 0, 0, prog⟩, 0) n).map recInts).flatten
/-- toyI's inputs (clk, dmem, go, imem: toyI_io.json's order) on cycle `c` of a run where `go` is high on
the cycles `go c`: the testbench answers with the memory's word at the pc and at acc, as the toy
reference's state after the steps taken so far gives them. -/
def insOf (go : Nat → Bool) (c : Nat) : RuntimeInput :=
  let k := ((List.range c).filter go).length
  let r := (toyRef.runN k ⟨true, 0, 0, prog⟩).1
  #[mk_bv 1 0, mk_bv 2 (r.mem r.acc).toNat, mk_bv 1 (if go c then 1 else 0), mk_bv 2 (r.mem r.pc).toNat]
/-- What toyI shows on its RVFI port by cycle `m`, read through the map's slots (interpretDesign). -/
def designWords (go : Nat → Bool) (m : Nat) : List (List Int × List Int) :=
  implStreamR RefMapF1.ToyI.DI RefMapF1.ToyI.spec (StateM.denote RefMapF1.ToyI.s0) (insOf go) 0 m
#guard designWords (fun c => c % 3 != 2) 12 == refWords 8
#guard designWords (fun c => c % 2 == 1) 12 == refWords 8
#guard (refWords 8).length == 12
EOF
lean_in -R "$OUT/thm" "$OUT/thm/Compose.lean" > "$OUT/Compose.out" 2>&1 \
  || { tail -8 "$OUT/Compose.out"; echo "FAIL: Compose.lean does not build"; exit 1; }
ax=$(tr '\n' ' ' < "$OUT/Compose.out" | sed 's/  */ /g' | grep -o "'toy_commit_streams' depends on axioms: \[[^]]*\]" || true)
want="'toy_commit_streams' depends on axioms: [propext, Classical.choice, Quot.sound, RefMapF1.SpecC.checked, RefMapF1.ToyI.checked]"
[[ "$ax" == "$want" ]] || { echo "FAIL: Compose.lean's axioms: '$ax'"; exit 1; }
echo "ok: Compose.lean: rtl_streams applied to the two verdicts; axioms standard + the two checked; toyI's RVFI stream computed on two stall patterns equals the toy reference's commit records"
echo "PASS rtl_commit_toy_test: spec facts, the toy core passes through its RVFI port, its mutant fails (comm acc, obs c#2), the theorem composes the verdicts"
