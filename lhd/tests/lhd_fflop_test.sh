#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# The fluid flop cell (graph/fflop.hpp). fflop_pipe.v instantiates the Verilog
# fflop of ware/fluid twice; fflop_pipe.prp is the same pipeline as a fluid body
# (each fluid stage is one fluid flop by default). Checks: semdiff pairs the two designs' fluid flops 100% (by
# name, after collapsing them into Fflop cells), lhd lec proves them equal, the
# explicit collapse (lhd pass fflop) is proved equal to its input and simulates
# through the expansion, and a mutant fflop (resends ignoring qRetry) is refuted.

set -u

LHD=lhd/lhd
FF=ware/fluid/fflop.v
V=lhd/tests/fflop_pipe.v
P=lhd/tests/fflop_pipe.prp
W="${TEST_TMPDIR:-/tmp/lhd_fflop_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

"$LHD" compile "$FF" "$V" --top fflop_pipe --emit-dir lg:"$W/v.lg" --workdir "$W/wv" -q 2>"$W/cv.err" \
  || fail "compile of the Verilog pipeline failed: $(cat "$W/cv.err")"
"$LHD" compile "$P" --top fflop_pipe --emit-dir lg:"$W/p.lg" --workdir "$W/wp" -q 2>"$W/cp.err" \
  || fail "compile of the Pyrope pipeline failed: $(cat "$W/cp.err")"

# 1. semdiff: both sides collapse into two Fflop cells named t1_s/t2_s.
"$LHD" pass semdiff --ref lg:"$W/v.lg" --impl lg:"$W/p.lg" --top fflop_pipe --stats \
  --set pass.semdiff.fflop=true >"$W/sd.log" 2>&1 || fail "semdiff failed: $(cat "$W/sd.log")"
grep -q "collapsed 4 fluid flop instance" "$W/sd.log" || fail "semdiff did not collapse 2+2 fluid flops: $(cat "$W/sd.log")"
grep -q "registers ref 2/2 paired (100.0%)" "$W/sd.log" || fail "the fluid flops do not pair 100%: $(cat "$W/sd.log")"

# 2. lec: Verilog fflop pipeline == Pyrope fluid stages.
"$LHD" lec --ref lg:"$W/v.lg" --impl lg:"$W/p.lg" --top fflop_pipe --set formal.effort=proof \
  --workdir "$W/lw" --result-json "$W/lec.json" -q >"$W/lec.log" 2>&1 || fail "lec refused: $(cat "$W/lec.log")"
grep -q '"proven-full"' "$W/lec.json" || fail "lec is not PROVEN-full: $(cat "$W/lec.json")"

# 3. lhd pass fflop: the collapsed library is proved equal to its input (the
#    expansion is fflop.v), and it compiles to Verilog through the expansion.
"$LHD" pass fflop --top fflop_pipe lg:"$W/v.lg" --emit-dir lg:"$W/vc.lg" >"$W/pf.log" 2>&1 \
  || fail "pass fflop failed: $(cat "$W/pf.log")"
grep -q "collapsed 2 fluid flop instance" "$W/pf.log" || fail "pass fflop did not collapse 2 instances: $(cat "$W/pf.log")"
"$LHD" lec --ref lg:"$W/v.lg" --impl lg:"$W/vc.lg" --top fflop_pipe --set formal.effort=proof \
  --workdir "$W/lwc" --result-json "$W/lecc.json" -q >"$W/lecc.log" 2>&1 || fail "lec of the collapse refused: $(cat "$W/lecc.log")"
grep -q '"proven-full"' "$W/lecc.json" || fail "collapsed != original: $(cat "$W/lecc.json")"
"$LHD" pass semdiff --ref lg:"$W/vc.lg" --impl lg:"$W/p.lg" --top fflop_pipe --stats --set pass.semdiff.fflop=true \
  >"$W/sd2.log" 2>&1 || fail "semdiff of the collapse failed"
grep -q "registers ref 2/2 paired (100.0%)" "$W/sd2.log" || fail "collapsed cells do not pair: $(cat "$W/sd2.log")"
"$LHD" compile lg:"$W/vc.lg" --top fflop_pipe --emit verilog:"$W/vc.v" --workdir "$W/wcg" -q 2>"$W/cg.err" \
  || fail "cgen of the collapsed library failed: $(cat "$W/cg.err")"
grep -q "shadowq" "$W/vc.v" || fail "the emitted Verilog lacks the expanded fluid flop"

# 4. A mutant fluid flop that resends without looking at qRetry is refuted.
sed -e 's/c1 = (priv_qValid & priv_qRetry);/c1 = priv_qValid;/' "$FF" >"$W/fflop_bug.v"
cmp -s "$FF" "$W/fflop_bug.v" && fail "the mutant edit did not apply"
"$LHD" compile "$W/fflop_bug.v" "$V" --top fflop_pipe --emit-dir lg:"$W/b.lg" --workdir "$W/wb" -q 2>/dev/null \
  || fail "compile of the mutant failed"
"$LHD" lec --ref lg:"$W/b.lg" --impl lg:"$W/p.lg" --top fflop_pipe --set formal.effort=proof \
  --workdir "$W/lwb" -q >"$W/lecb.log" 2>&1
rc=$?
[ "$rc" = 10 ] || fail "the mutant was not refuted (exit $rc): $(cat "$W/lecb.log")"
# A fluid flop is collapsed only after lhd lec proves its def equivalent to
# fflop.v (pass/lec/fflop_verify): the mutant keeps its instances, and says why.
"$LHD" pass fflop --top fflop_pipe lg:"$W/b.lg" --emit-dir lg:"$W/bc.lg" >"$W/pfb.log" 2>&1 \
  || fail "pass fflop of the mutant failed: $(cat "$W/pfb.log")"
grep -q "collapsed 0 fluid flop instance" "$W/pfb.log" || fail "the mutant fluid flop was collapsed: $(cat "$W/pfb.log")"
grep -q "fflop-not-collapsed" "$W/pfb.log" || fail "the refused mutant gave no reason: $(cat "$W/pfb.log")"

# 4b. A module that is only NAMED fluid (my_fluid_buf: fflop.v with its registers
#     renamed) is a fluid flop by behaviour: collapsed after the proof, and the
#     collapse is proved equal to the Pyrope fluid stages.
sed -e 's/^module fflop$/module my_fluid_buf/' -e 's/\bshadowq\b/skid_data/g' -e 's/\bshadowValid\b/skid_valid/g' \
    -e 's/\bpriv_qValidla2\b/out_valid/g' "$FF" >"$W/my_fluid_buf.v"
grep -q "module my_fluid_buf" "$W/my_fluid_buf.v" || fail "the rename edit did not apply"
sed -e 's/fflop #(.Size(8))/my_fluid_buf #(.Size(8))/' "$V" >"$W/fluid_pipe.v"
"$LHD" compile "$W/my_fluid_buf.v" "$W/fluid_pipe.v" --top fflop_pipe --emit-dir lg:"$W/n.lg" --workdir "$W/wn" -q 2>/dev/null \
  || fail "compile of the renamed fluid flop failed"
"$LHD" pass fflop --top fflop_pipe lg:"$W/n.lg" --emit-dir lg:"$W/nc.lg" >"$W/pfn.log" 2>&1 \
  || fail "pass fflop of the renamed fluid flop failed: $(cat "$W/pfn.log")"
grep -q "collapsed 2 fluid flop instance" "$W/pfn.log" || fail "my_fluid_buf was not collapsed: $(cat "$W/pfn.log")"
"$LHD" lec --ref lg:"$W/n.lg" --impl lg:"$W/p.lg" --top fflop_pipe --set formal.effort=proof \
  --workdir "$W/lwn" --result-json "$W/lecn.json" -q >"$W/lecn.log" 2>&1 || fail "lec of my_fluid_buf refused: $(cat "$W/lecn.log")"
grep -q '"proven-full"' "$W/lecn.json" || fail "my_fluid_buf != the Pyrope fluid stages: $(cat "$W/lecn.json")"

# 5. ::[fflop=false] opts a body out: its stages keep the register lowering.
sed -e 's/pub fluid fflop_pipe(/pub fluid fflop_pipe::[fflop=false](/' "$P" >"$W/fflop_off.prp"
cmp -s "$P" "$W/fflop_off.prp" && fail "the opt-out edit did not apply"
"$LHD" compile "$W/fflop_off.prp" --top fflop_pipe --emit verilog:"$W/off.v" --workdir "$W/woff" -q 2>/dev/null \
  || fail "compile of the fflop=false variant failed"
grep -q "___fflop" "$W/off.v" && fail "fflop=false still instantiates the fflop mod"
"$LHD" compile "$P" --top fflop_pipe --emit verilog:"$W/on.v" --workdir "$W/won" -q 2>/dev/null || fail "compile (default) failed"
grep -q "___fflop" "$W/on.v" || fail "the default lowering does not instantiate the fflop mod"
# (No LEC between the two: they differ only in an absent token's payload, which
# the register lowering holds and fflop.v reloads; r exposes it while invalid.)

echo "PASS: lhd_fflop_test"
