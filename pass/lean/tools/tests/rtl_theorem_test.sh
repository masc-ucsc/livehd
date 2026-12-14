#!/usr/bin/env bash
set -euo pipefail
# rtl_theorem_test.sh: LIFT's RTL theorem (milestone M3a, `LIFT.fast_rtl_streams`) on a toy design, with
# the existing refinement-map checker (proof/sym_refmap.lean). Needs no lhd: the certificates are
# lhd's exports, committed in fixtures/rtl_theorem_test/ (the .sv files are their sources).
#
#   ctrS  the toy spec: a 4-bit counter; one channel `step`, always allowed, presents the count
#   ctrI  the toy design: counts on the cycles where its input `go` is high, holds otherwise
#   ctrM  ctrI's mutant: on a stall at count 7 it counts anyway
#
#   specfacts ctrS   SPEC FACTS PROVED (exit 0), emitted as an F1 theorem file on the literal
#   refmap ctrI      REFINEMENT PROVED (exit 0), emitted as an F1 theorem file on the literals
#   refmap ctrM      NOT A REFINEMENT (step): [comm c] (exit 1): the negative control
#   the two theorem files build, their guards tying each literal to its certificate file (the
#     spec's literal is the one the test instance's gated proof uses, RTLTheoremTestCert.lean)
#   Compose.lean     applies LIFT.RTLTheoremTest.rtl_streams (gated, kernel-only: the toy model's
#                    refinement of ctrS proved by evaluating the certificate) to the two verdicts:
#                    it builds, its axioms are the standard three and the two verdicts' `checked`;
#                    and #guards compute ctrI's stream (interpretDesign, from its ports) on two
#                    stall patterns: the counts 0, 1, 2, ... in order, as the theorem says
#
# Runs against formal/lean/.olean-dev (formal/lean/.build-proj.sh). OUT: the work folder.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"
OUT="${OUT:-$ROOT/generated/master_port/rtl_theorem_test}"
FX="$SCRIPT_DIR/fixtures/rtl_theorem_test"
bash "$SCRIPT_DIR/check_fresh.sh" "$ROOT" || exit 1
rm -rf -- "$OUT"
mkdir -p "$OUT/thm" "$OUT/olean"
cp "$FX"/ctr?.dcert "$FX"/ctr?_io.json "$FX"/ctr?.refmap "$OUT/"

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
run1() { # <mode> <expect> <refmap> args...: the last RESULT is exactly <expect>, with its exit code
  local mode=$1 expect=$2 rm=$3; shift 3
  local log="$OUT/run_$(( ++N )).log" rc got
  lean_in --run "$ROOT/pass/lean/tools/proof/sym_refmap.lean" "$mode" "$OUT/$rm.refmap" "$@" \
    "work:$OUT/work_$N" > "$log" 2>&1 && rc=0 || rc=$?
  got=$(grep -o 'RESULT: [A-Z -]*' "$log" | tail -1 | sed 's/RESULT: //; s/[ -]*$//')
  if [[ "$got" != "$expect" || "$rc" != "$(rc_of "$expect")" ]]; then
    tail -6 "$log"; echo "FAIL: $mode $rm $* -- expected '$expect' exit $(rc_of "$expect"), got '$got' exit $rc"; exit 1
  fi
  echo "ok: $mode $rm -> $got (exit $rc)"
}

# ctrI's literal (the certificate half of lhd's ctrI_Lgraph.lean, cert_module.py)
lean_in -R "$FX" -o "$OUT/olean/CtrILit.olean" "$FX/CtrILit.lean" > "$OUT/lit.out" 2>&1 \
  || { tail -5 "$OUT/lit.out"; echo "FAIL: CtrILit.lean"; exit 1; }
# the test instance (the spec's literal, the toy model's proofs) and its gate: no library module
# imports them
for m in RTLTheoremTestCert RTLTheoremTest RTLTheoremTestAudit; do
  lean_in -R "$FX" -o "$OUT/olean/$m.olean" "$FX/$m.lean" > "$OUT/$m.out" 2>&1 \
    || { tail -8 "$OUT/$m.out"; echo "FAIL: $m.lean does not build"; exit 1; }
done
want=$(grep -c '^#audit_axioms' "$FX/RTLTheoremTestAudit.lean")
got=$(tr '\n' ' ' < "$OUT/RTLTheoremTestAudit.out" | grep -oE "depends on axioms: \[[^]]*\]|does not depend on any axioms" \
  | grep -cE '^(does not depend on any axioms|depends on axioms: \[(propext|Classical\.choice|Quot\.sound)(, (propext|Classical\.choice|Quot\.sound))*\])$')
[[ $want -gt 0 && $got -eq $want ]] || { echo "FAIL: $got of $want gate lines name only the standard axioms"; exit 1; }
echo "ok: the test instance builds; its $got gate lines name only the standard axioms"
LIT_S="litS:RTLTheoremTestCert=LIFT.RTLTheoremTest.ctrS_designCert"
run1 specfacts "SPEC FACTS PROVED" ctrS emit:f1:"$OUT/thm/SpecF.lean" lit "$LIT_S"
run1 refmap "REFINEMENT PROVED" ctrI emit:f1:"$OUT/thm/CtrI.lean" lit litI:CtrILit=ctrI_designCert "$LIT_S"
run1 refmap "NOT A REFINEMENT" ctrM
grep -q 'NOT A REFINEMENT (step): \[comm c\]' "$OUT/run_$N.log" \
  || { tail -4 "$OUT/run_$N.log"; echo "FAIL: ctrM's check does not fail on comm c"; exit 1; }

for m in SpecF CtrI; do
  lean_in -R "$OUT/thm" -o "$OUT/olean/$m.olean" "$OUT/thm/$m.lean" > "$OUT/$m.out" 2>&1 \
    || { tail -8 "$OUT/$m.out"; echo "FAIL: the theorem file $m.lean does not build"; exit 1; }
done
echo "ok: the theorem files build (the literals' guards pass)"

cat > "$OUT/thm/Compose.lean" <<'EOF'
import SpecF
import CtrI
import RTLTheoremTest
open HDLProof HDLProof.Check Compiler Projection Projection.MemProjection

/-- `LIFT.RTLTheoremTest.rtl_streams` on the two verdicts sym_refmap emitted: the toy engine's stream and
ctrI's agree, on any inputs of the map's widths on which ctrI answers no response. -/
theorem toy_streams {ins : Nat → RuntimeInput}
    (hins : ∀ n, (ins n).toList.map BV.width = RefMapF1.CtrI.spec.inv.inW)
    (hED : ImplObeysR RefMapF1.CtrI.DI RefMapF1.CtrI.spec (StateM.denote RefMapF1.CtrI.s0) ins
      LIFT.RTLTheoremTest.ctrEnv)
    (img : HDLProof.Run.Image) (tohost : Option Nat) :
    ∀ n m, Theory.PrefixAgree
      ((LIFT.RTLTheoremTest.ctrEngine.exec LIFT.RTLTheoremTest.ctrEvents (LIFT.RTLTheoremTest.ctrEngine.load img tohost)).stream
        (specOf LIFT.RTLTheoremTest.ctrS_designCert RefMapF1.SpecF.spec) 0 n)
      (implStreamR RefMapF1.CtrI.DI RefMapF1.CtrI.spec (StateM.denote RefMapF1.CtrI.s0) ins 0 m) :=
  LIFT.RTLTheoremTest.rtl_streams RefMapF1.SpecF.checked ⟨rfl, rfl, rfl⟩ RefMapF1.CtrI.checked ⟨rfl, rfl, rfl⟩ rfl
    hins (fun _ _ _ => rfl) hED img tohost

#print axioms toy_streams

/-- ctrI's inputs (clk, go), `go` high on the cycles `go n`. -/
def insOf (go : Nat → Bool) (n : Nat) : RuntimeInput := #[mk_bv 1 0, mk_bv 1 (if go n then 1 else 0)]
/-- The counts ctrI presents on `step` by cycle `m`, read from its ports (interpretDesign). -/
def counts (go : Nat → Bool) (m : Nat) : List (List Int) :=
  (implStreamR RefMapF1.CtrI.DI RefMapF1.CtrI.spec (StateM.denote RefMapF1.CtrI.s0) (insOf go) 0 m).map (·.1)
#guard counts (fun n => n % 3 != 2) 30 == (List.range 20).map (fun k => [((k % 16 : Nat) : Int)])
#guard counts (fun n => n % 5 == 1 || n % 5 == 4) 50 == (List.range 20).map (fun k => [((k % 16 : Nat) : Int)])
EOF
lean_in -R "$OUT/thm" "$OUT/thm/Compose.lean" > "$OUT/Compose.out" 2>&1 \
  || { tail -8 "$OUT/Compose.out"; echo "FAIL: Compose.lean does not build"; exit 1; }
ax=$(grep -o "'toy_streams' depends on axioms: \[.*\]" "$OUT/Compose.out" || true)
want="'toy_streams' depends on axioms: [propext, Classical.choice, Quot.sound, RefMapF1.CtrI.checked, RefMapF1.SpecF.checked]"
[[ "$ax" == "$want" ]] || { echo "FAIL: Compose.lean's axioms: '$ax'"; exit 1; }
echo "ok: Compose.lean: rtl_streams applied to the two verdicts; axioms standard + the two checked; ctrI's stream computed on two stall patterns"
echo "PASS rtl_theorem_test: spec facts, the design passes, its mutant fails (comm c), the theorem composes the verdicts"
