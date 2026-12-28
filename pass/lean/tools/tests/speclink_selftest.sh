#!/usr/bin/env bash
set -euo pipefail
# Self-test of the spec link (`sym_refmap speclink`, `Check.SpecLink`): a spec model written by hand in
# Lean, tied to the spec certificate the other checkers read.
#
# The fixture spec `lnk` (yosys-slang -> LGraph -> DCERT4): registers n (2 bits) and r (4 bits);
#   add  (sel 0, response x): r := r + x (modulo 16), n := n + 1 (modulo 4); always allowed
#   clr  (sel 1): r := 0; allowed while r is not 0
#   get  (sel 2): presents r; n := n - 1 while n is not 0; allowed while n is not 0
# Its model `LnkModel.M` (a Lean module written here), rendered to text by `SpecModel.render`:
#   the model                         SPEC LINK PROVED (exit 0), on fp, ir and vc
#   add's next r off by one           SPEC LINK FAILS: [next add r], its counterexample file
#   clr always allowed                SPEC LINK FAILS: [allow clr]
#   get presents n                    SPEC LINK FAILS: [out get #0 (r_o)]
#   get decrements n from 0           SPEC LINK FAILS: [next get n] (the next value is compared on
#                                     every state, allowed or not)
#   registers in another order        exit 2 before the run (the certificate's flop names)
#   add without its response word     REFUSED (the model's shape), exit 4
#   a lying solver                    CHECK REJECTED (exit 6)
#   text that is not a model          exit 2
#   emit:f1: without model:           exit 2
# The F1 file (`emit:f1:`, `lit`, `model:LnkModel=LnkModel.M`) compiles with its guards (the literal's
# and the model text's `SpecModel.parseIs`), axioms standard + `checked`; `Use.lean` derives facts of
# `specOf` from the verdict and the model by evaluation (`SpecLinkChecked.ok`): what get presents in one
# state, and that clr's next state has r = 0 in every normalized state; axioms standard + the verdict.
# A model text equal in meaning to the Lean constant but not the same text passes the check and fails
# the F1 file's guard (the build fails).
#
# SYM_NAT=<dir with a native sym_refmap> uses it; otherwise the driver runs interpreted against
# formal/lean/.olean-dev (build it with formal/lean/.build-proj.sh).

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"
OUT="${OUT:-$ROOT/generated/master_port/speclink_selftest}"
LHD="${LHD:-$ROOT/bazel-bin/lhd/lhd}"
SYM_NAT="${SYM_NAT:-}"
[[ -x "$LHD" ]] || { echo "build //lhd:lhd first" >&2; exit 2; }
bash "$SCRIPT_DIR/check_fresh.sh" "$ROOT" || exit 1
[[ -z "$SYM_NAT" ]] || bash "$SCRIPT_DIR/check_fresh.sh" "$ROOT" "$SYM_NAT" sym_refmap || exit 1
rm -rf -- "$OUT"
mkdir -p "$OUT/thm"
T="$OUT/thm"

cat > "$OUT/lnk.sv" <<'EOF'
module lnk(input clk, input [1:0] sel, input [3:0] x,
           output ok_add, output ok_clr, output ok_get, output [3:0] r_o);
  reg [1:0] n;
  reg [3:0] r;
  assign ok_add = 1'b1;
  assign ok_clr = r != 4'd0;
  assign ok_get = n != 2'd0;
  assign r_o = r;
  always @(posedge clk) begin
    if (sel == 2'd0) begin r <= r + x; n <= n + 2'd1; end
    else if (sel == 2'd1) r <= 4'd0;
    else if (sel == 2'd2 && n != 2'd0) n <= n - 2'd1;
  end
endmodule
EOF
"$LHD" compile "$OUT/lnk.sv" --reader yosys-slang --top lnk --set yosys.setundef=zero --set yosys.split_registers=false \
  --emit-dir "lg:$OUT/lnk_lg" --workdir "$OUT/lnk_cw" > "$OUT/lnk.compile.log" 2>&1 \
  || { tail -5 "$OUT/lnk.compile.log"; echo "FAIL: compile lnk"; exit 1; }
"$LHD" compile "lg:$OUT/lnk_lg" --top lnk --workdir "$OUT/lnk_lw" --emit-dir "lean:$OUT/lnk_lean" \
  --set formal.lean.mode=verified_compiler > "$OUT/lnk.lean.log" 2>&1 \
  || { grep -o '"message":"[^"]*' "$OUT/lnk.lean.log" | head -3; echo "FAIL: certificate lnk"; exit 1; }

lean_c() { (cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev:$T" lean "$@"); }

# the models: the right one and its mutants, each a Lean module; `render` writes each one's text
cat > "$T/LnkModel.lean" <<'EOF'
import HDLProof.Check.SpecLink
open HDLProof.Check

namespace LnkModel
open ME

/-- The fixture spec `lnk`, written by hand: registers n, r (the certificate's flop order). -/
def M : SpecModel :=
  { regs := [("n", 2), ("r", 4)],
    chans := [
      { name := "add", rws := [4], allow := lit 1, out := [],
        next := [inc 2 (reg 0), wrap 4 (add (reg 1) (resp 0))] },
      { name := "clr", rws := [], allow := ne (reg 1) (lit 0), out := [], next := [reg 0, lit 0] },
      { name := "get", rws := [], allow := ne (reg 0) (lit 0), out := [reg 1],
        next := [ite (ne (reg 0) (lit 0)) (dec 2 (reg 0)) (reg 0), reg 1] }] }

def setChan (i : Nat) (f : MChan → MChan) : SpecModel :=
  { M with chans := M.chans.modify i f }

def nextR1 : SpecModel := setChan 0 fun m => { m with next := [inc 2 (reg 0), add (add (reg 1) (resp 0)) (lit 1)] }
def clrAll : SpecModel := setChan 1 fun m => { m with allow := lit 1 }
def getN : SpecModel := setChan 2 fun m => { m with out := [reg 0] }
def getDec : SpecModel := setChan 2 fun m => { m with next := [dec 2 (reg 0), reg 1] }
def swapped : SpecModel := { M with regs := [("r", 4), ("n", 2)] }
def noResp : SpecModel := setChan 0 fun m => { m with rws := [] }
/-- The same meaning as `M`, another text: add's allowed bit is 2 (nonzero) instead of 1. -/
def same2 : SpecModel := setChan 0 fun m => { m with allow := lit 2 }

end LnkModel
EOF
cat > "$T/render.lean" <<'EOF'
import LnkModel
open HDLProof.Check
def main (args : List String) : IO Unit := do
  let d := args.headD "."
  for (n, M) in [("M", LnkModel.M), ("nextR1", LnkModel.nextR1), ("clrAll", LnkModel.clrAll),
      ("getN", LnkModel.getN), ("getDec", LnkModel.getDec), ("swapped", LnkModel.swapped),
      ("noResp", LnkModel.noResp), ("same2", LnkModel.same2)] do
    IO.FS.writeFile s!"{d}/{n}.model" M.render
    -- the text denotes the model it was rendered from
    unless SpecModel.parseIs M.render M do throw (IO.userError s!"{n}: parse (render M) is not M")
EOF
lean_c -R "$T" -o "$T/LnkModel.olean" "$T/LnkModel.lean" > "$T/LnkModel.out" 2>&1 \
  || { tail -5 "$T/LnkModel.out"; echo "FAIL: the model module"; exit 1; }
lean_c --run "$T/render.lean" "$OUT" > "$T/render.out" 2>&1 || { cat "$T/render.out"; echo "FAIL: render"; exit 1; }
echo "(model (regs (n 2) (r 4)) (chan add" > "$OUT/broken.model"
echo "ok: the model module compiles; render writes 8 model texts, each parsing back to its model"

chans='chan add sel:sel=0 resp:x allow:ok_add
chan clr sel:sel=1 allow:ok_clr
chan get sel:sel=2 obs:r_o allow:ok_get'
for m in M nextR1 clrAll getN getDec swapped noResp same2 broken; do
  printf 'spec lnk_lean/lnk.dcert\nmodel %s.model\n%s\n' "$m" "$chans" > "$OUT/$m.speclink"
done

N=0
rc_of() {
  case "$1" in
    "SPEC LINK PROVED") echo 0 ;;
    "SPEC LINK FAILS") echo 1 ;;
    "REFUSED") echo 4 ;;
    "CHECK REJECTED") echo 6 ;;
    *) echo x ;;
  esac
}
drv() { # <speclink file> args... -> RC, LOG
  LOG="$OUT/run_$(( ++N )).log"
  if [[ -n "$SYM_NAT" ]]; then
    "$SYM_NAT/sym_refmap" speclink "$@" "work:$OUT/work_$N" > "$LOG" 2>&1 && RC=0 || RC=$?
  else
    (cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev" lean --run "$ROOT/pass/lean/tools/proof/sym_refmap.lean" \
      speclink "$@" "work:$OUT/work_$N") > "$LOG" 2>&1 && RC=0 || RC=$?
  fi
}
run() { # <expect> <model> args...: the last RESULT is exactly <expect>, with its exit code
  local expect=$1 m=$2; shift 2
  drv "$OUT/$m.speclink" "$@"
  local got
  got=$(grep -o 'RESULT: [A-Z -]*' "$LOG" | tail -1 | sed 's/RESULT: //; s/[ -]*$//')
  if [[ "$got" != "$expect" || "$RC" != "$(rc_of "$expect")" ]]; then
    tail -8 "$LOG"; echo "FAIL: speclink $m $* -- expected '$expect' exit $(rc_of "$expect"), got '$got' exit $RC"; exit 1
  fi
  echo "ok: speclink $m $* -> $got (exit $RC)"
}
has() { grep -qF -- "$1" "$LOG" || { tail -8 "$LOG"; echo "FAIL: run $N has no line '$1'"; exit 1; }; }
exit2() { # <message> <model> args...: exit 2 with the message, before the run
  local msg=$1 m=$2; shift 2
  drv "$OUT/$m.speclink" "$@"
  [[ "$RC" == 2 ]] && grep -qF -- "$msg" "$LOG" || { cat "$LOG"; echo "FAIL: speclink $m $* -- expected exit 2 and '$msg', got exit $RC"; exit 1; }
  echo "ok: speclink $m $* -> exit 2 ($msg)"
}

for sim in fp ir vc; do run "SPEC LINK PROVED" M "sim:$sim"; done
has "spec link: 3 channel(s), 2 register(s), 10 obligation(s)"
run "SPEC LINK FAILS" nextR1
has "RESULT: SPEC LINK FAILS: [next add r]"
f=$(ls "$OUT/work_$N"/cex_next_add_r.txt) || { echo "FAIL: no counterexample file"; exit 1; }
grep -q '^  response 0 = ' "$f" || { cat "$f"; echo "FAIL: the counterexample has no response word"; exit 1; }
run "SPEC LINK FAILS" clrAll
has "RESULT: SPEC LINK FAILS: [allow clr]"
run "SPEC LINK FAILS" getN
has "RESULT: SPEC LINK FAILS: [out get #0 (r_o)]"
run "SPEC LINK FAILS" getDec
has "RESULT: SPEC LINK FAILS: [next get n]"
exit2 "are not the certificate's flops in order" swapped
run "REFUSED" noResp
has "add: response widths [], the table's [4]"
cat > "$OUT/liar.sh" <<'EOF'
#!/usr/bin/env bash
printf 's UNSATISFIABLE\n'; : > "$2"; exit 20
EOF
chmod +x "$OUT/liar.sh"
run "CHECK REJECTED" nextR1 "solver:$OUT/liar.sh"
exit2 "is never closed in the model text" broken
exit2 "emit:f1: needs model:<module>=<constant>" M "emit:f1:$T/LnkLink.lean"

# the F1 file, on the certificate's Lean literal (its certificate half, as refmap_selftest builds it)
python3 "$ROOT/pass/lean/Exporter/DesignCert/scripts/cert_module.py" "$OUT/lnk_lean/lnk_Lgraph.lean" "$T/lnk_Lgraph.lean" \
  || { echo "FAIL: cut the literal"; exit 1; }
lean_c -R "$T" -o "$T/lnk_Lgraph.olean" "$T/lnk_Lgraph.lean" > "$T/lnk_Lgraph.out" 2>&1 \
  || { tail -5 "$T/lnk_Lgraph.out"; echo "FAIL: the literal module"; exit 1; }
run "SPEC LINK PROVED" M "emit:f1:$T/LnkLink.lean" lit model:LnkModel=LnkModel.M
grep -q 'axiom checked : SpecLinkChecked 20000 200 DS spec LnkModel.M' "$T/LnkLink.lean" \
  || { echo "FAIL: the statement is not SpecLinkChecked on the model constant"; exit 1; }
grep -q '#guard SpecModel.parseIs modelS LnkModel.M' "$T/LnkLink.lean" || { echo "FAIL: no model guard"; exit 1; }
cat > "$T/Use.lean" <<'EOF'
import LnkLink
open Compiler Projection HDLProof HDLProof.Sym HDLProof.Check

namespace LnkUse

/-- n = 1, r = 5. -/
def σ0 : StateM := ⟨#[mk_bv 2 1, mk_bv 4 5], #[]⟩

theorem σ0_norm : SpecNorm RefMapF1.LnkLink.spec σ0 := by
  unfold SpecNorm SpecSt; decide

/-- In that state, get is allowed and presents r = 5: read off the model by evaluation. -/
theorem get_presents : (specOf RefMapF1.LnkLink.DS RefMapF1.LnkLink.spec).en σ0 2 = true
    ∧ (specOf RefMapF1.LnkLink.DS RefMapF1.LnkLink.spec).out σ0 2 = [5] := by
  have h := RefMapF1.LnkLink.checked.ok
  rw [h.en σ0 2 σ0_norm, h.out σ0 2 σ0_norm]
  decide

/-- In every normalized state, clr leaves r = 0. -/
theorem clr_zero (σ : StateM) (hσ : SpecNorm RefMapF1.LnkLink.spec σ) :
    ((specOf RefMapF1.LnkLink.DS RefMapF1.LnkLink.spec).δ σ 1 []).flops[1]? = some (mk_bv 4 0) := by
  rw [RefMapF1.LnkLink.checked.ok.δ σ 1 [] hσ]
  rfl

end LnkUse

#print axioms LnkUse.get_presents
#print axioms LnkUse.clr_zero
EOF
for f in LnkLink Use; do
  lean_c -R "$T" -o "$T/$f.olean" "$T/$f.lean" > "$T/$f.out" 2>&1 \
    || { tail -8 "$T/$f.out"; echo "FAIL: theorem file $f"; exit 1; }
done
axioms() { tr '\n' ' ' < "$1" | grep -o "depends on axioms: \[[^]]*\]" | tr -s ' ' | sort -u; }
[[ "$(axioms "$T/LnkLink.out")" == "depends on axioms: [propext, Classical.choice, Quot.sound, checked]" ]] \
  || { cat "$T/LnkLink.out"; echo "FAIL: LnkLink axioms"; exit 1; }
[[ "$(axioms "$T/Use.out")" == "depends on axioms: [propext, Classical.choice, Quot.sound, RefMapF1.LnkLink.checked]" ]] \
  || { cat "$T/Use.out"; echo "FAIL: Use axioms"; exit 1; }
echo "ok: the F1 file compiles with its guards; Use.lean derives specOf's events from the model (axioms standard + the verdict)"
# a text of the same meaning, not the constant's: the check passes, the F1 file's guard fails the build
mkdir -p "$T/bad"
run "SPEC LINK PROVED" same2 "emit:f1:$T/bad/LnkLink.lean" lit model:LnkModel=LnkModel.M
if lean_c -R "$T/bad" -o "$T/bad/LnkLink.olean" "$T/bad/LnkLink.lean" > "$T/bad/LnkLink.out" 2>&1; then
  echo "FAIL: the F1 file built on a model text that is not the constant's"; exit 1
fi
grep -q 'SpecModel.parseIs' "$T/bad/LnkLink.out" || { cat "$T/bad/LnkLink.out"; echo "FAIL: the build failed, not at the model guard"; exit 1; }
echo "ok: a model text that is not the constant's fails the F1 file's guard"
echo "PASS speclink_selftest"
