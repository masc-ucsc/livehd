#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# The fluid flop cell (graph/fflop.hpp). fflop_pipe.v instantiates the Verilog
# fflop of tech/rtl/fluid twice; fflop_pipe.prp is the same pipeline as a fluid body
# (each fluid stage is one fluid flop by default). Checks: semdiff pairs the two designs' fluid flops 100% (by
# name, after collapsing them into Fflop cells), lhd lec proves them equal, the
# explicit collapse (lhd pass fflop) is proved equal to its input and simulates
# through the expansion, and a mutant fflop (resends ignoring qRetry) is refuted.

set -u

LHD=lhd/lhd
FF=tech/rtl/fluid/fflop.v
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

# An unchanged run must reuse the prerequisite fluid-flop proofs as well as the top verdict.
"$LHD" lec --ref lg:"$W/v.lg" --impl lg:"$W/p.lg" --top fflop_pipe --set formal.effort=proof \
  --workdir "$W/lw" --stats >"$W/warm.log" 2>&1 || fail "warm lec refused: $(cat "$W/warm.log")"
grep -Eq 'lec\[fflop-cache\]: [1-9][0-9]* hit\(s\), 0 stored' "$W/warm.log" || fail "missing fluid-flop proof reuse"

# 2b. A stage whose check only ends in a bounded proof (its valid also needs two
#     swapping bits to differ, which induction cannot show) is not collapsed, and
#     a rerun must not repeat that check. The replayed certificate must stay
#     bounded: read as a full proof it would collapse the stage and hide the bits.
perl -0pe "s/qValid = priv_qValid;/qValid = priv_qValid & (ring_a ^ ring_b);/; s/  logic          priv_qValid;/  logic ring_a, ring_b;\n  always \@(posedge clk) begin\n    ring_a <= reset ? 1'b1 : ring_b;\n    ring_b <= reset ? 1'b0 : ring_a;\n  end\n  logic          priv_qValid;/" \
  "$FF" >"$W/fflop_ring.v"
sed -e "s/ring_b <= reset ? 1'b0/ring_b <= reset ? 1'b1/" "$W/fflop_ring.v" >"$W/fflop_dead.v"
[ "$(grep -c ring_a "$W/fflop_ring.v")" = 4 ] && ! cmp -s "$W/fflop_ring.v" "$W/fflop_dead.v" || fail "the ring edits did not apply"
for v in ring dead; do
  "$LHD" compile "$W/fflop_$v.v" "$V" --top fflop_pipe --emit-dir lg:"$W/$v.lg" --workdir "$W/w$v" -q 2>/dev/null || fail "compile of fflop_$v failed"
done
ring_lec() {  # $1=impl; the log is $W/ring.log
  "$LHD" lec --ref lg:"$W/v.lg" --impl lg:"$W/$1.lg" --top fflop_pipe --set formal.effort=proof --set formal.simfail_run=false --workdir "$W/lwr" --stats >"$W/ring.log" 2>&1
}
ring_lec ring || fail "lec of the ring stage failed: $(cat "$W/ring.log")"
grep -Eq "lec: 'fflop_pipe' PROVEN-bounded" "$W/ring.log" || fail "the ring stage is not a bounded proof: $(cat "$W/ring.log")"
grep -Eq 'lec\[fflop-cache\]: 0 hit\(s\), 2 stored' "$W/ring.log" || fail "the bounded stage check was not stored: $(cat "$W/ring.log")"
rm -f "$W/lwr/formal_cache.json"  # only the stage certificates replay
ring_lec ring || fail "warm lec of the ring stage failed: $(cat "$W/ring.log")"
grep -Eq 'lec\[fflop-cache\]: 2 hit\(s\), 0 stored' "$W/ring.log" || fail "the bounded stage check was repeated: $(cat "$W/ring.log")"
grep -Eq "lec: 'fflop_pipe' PROVEN-bounded" "$W/ring.log" || fail "a replayed bounded certificate changed the verdict: $(cat "$W/ring.log")"
ring_lec dead
rc=$?
[ "$rc" = 10 ] || fail "a stage that never turns valid was not refuted (exit $rc): $(cat "$W/ring.log")"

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
  --workdir "$W/lw" -q >"$W/lecb.log" 2>&1
rc=$?
[ "$rc" = 10 ] || fail "the mutant was not refuted (exit $rc): $(cat "$W/lecb.log")"
# A fluid flop is collapsed only after lhd lec proves its def equivalent to
# fflop.v (pass/lec/fflop_verify): the mutant keeps its instances, and says why.
"$LHD" pass fflop --top fflop_pipe lg:"$W/b.lg" --emit-dir lg:"$W/bc.lg" >"$W/pfb.log" 2>&1 \
  || fail "pass fflop of the mutant failed: $(cat "$W/pfb.log")"
grep -q "collapsed 0 fluid flop instance" "$W/pfb.log" || fail "the mutant fluid flop was collapsed: $(cat "$W/pfb.log")"
grep -q "fflop-not-collapsed" "$W/pfb.log" || fail "the refused mutant gave no reason: $(cat "$W/pfb.log")"

# Two instances of a body that ignores clear. Only the one with clear tied low is equivalent.
sed -e "s/reset || clear/reset/g" -e "s/~clear \& //g" "$FF" >"$W/fflop_noclear.v"
sed -e "/t1_s(/s/clear(1'b0)/clear(a_valid)/" "$V" >"$W/mixed_clear.v"
"$LHD" compile "$W/fflop_noclear.v" "$W/mixed_clear.v" --top fflop_pipe --emit-dir lg:"$W/mixed.lg" \
  --workdir "$W/wmixed" -q || fail "mixed-clear pipe failed to compile"
"$LHD" pass fflop --top fflop_pipe lg:"$W/mixed.lg" --emit-dir lg:"$W/mixedc.lg" >"$W/mixed.log" 2>&1 \
  || fail "mixed-clear collapse failed"
grep -q "collapsed 1 fluid flop instance" "$W/mixed.log" || fail "expected only the tied-clear instance to collapse: $(cat "$W/mixed.log")"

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

# 6. A mascrtl retry stage (tech/rtl/fluid/stage_flop_retry.v: negedge q, posedge
#    valid/shadow) is a fluid flop when every input it samples at the fall comes
#    from a posedge flop or a fluid flop: then it is proved against fflop.v with
#    registered inputs/outputs (negedge flops retimed, graph/fflop.cpp).
SF=tech/rtl/fluid/stage_flop_retry.v
RC=tech/rtl/fluid/retry_common.v
perl -0pe 's/module stage_flop_retry/module fluid_retry_stage/; s/\n\s*,input\s+ReclkIOType\s+rci[^\n]*//; s/\n\s*,output\s+ReclkIOType\s+rco[^\n]*//; s/always \@\(posedge clk\) begin\s*if \(\(rci\.cmd == Reclock_Clear\) \|\| reset\) begin\s*rco\.cmd <= 0;\s*end\s*end//' \
  "$SF" >"$W/fluid_retry_stage.v"
grep -q "rci\|rco" "$W/fluid_retry_stage.v" && fail "the reclock ports were not removed"
grep -q "negedge clk" "$W/fluid_retry_stage.v" || fail "the retry stage lost its negedge q"
cat >"$W/rpipe.v" <<'EOF'
module fflop_pipe(input clock, input reset, input [7:0] a, input a_valid, output a_retry,
                  output [7:0] r, output r_valid, input r_retry);
  reg r_retry_q;
  always @(posedge clock) r_retry_q <= r_retry;
  wire [7:0] t1; wire t1_valid; wire t1_retry;
  STAGE #(.Size(8)) t1_s(.clk(clock), .reset(reset),CLR .din(a + 8'd1), .dinValid(a_valid), .dinRetry(a_retry),
                         .q(t1), .qRetry(t1_retry), .qValid(t1_valid));
  STAGE #(.Size(8)) t2_s(.clk(clock), .reset(reset),CLR .din(t1), .dinValid(t1_valid), .dinRetry(t1_retry),
                         .q(r), .qRetry(r_retry_q), .qValid(r_valid));
endmodule
EOF
sed -e 's/STAGE/fflop/g' -e "s/CLR/ .clear(1'b0),/g" "$W/rpipe.v" >"$W/rpipe_ff.v"
sed -e 's/STAGE/fluid_retry_stage/g' -e 's/CLR//g' "$W/rpipe.v" >"$W/rpipe_rs.v"
"$LHD" compile "$FF" "$W/rpipe_ff.v" --top fflop_pipe --emit-dir lg:"$W/rf.lg" --workdir "$W/wrf" -q 2>/dev/null \
  || fail "compile of the registered fflop pipe failed"
"$LHD" compile "$RC" "$W/fluid_retry_stage.v" "$W/rpipe_rs.v" --top fflop_pipe --emit-dir lg:"$W/rs.lg" --workdir "$W/wrs" -q 2>"$W/crs.err" \
  || fail "compile of the retry-stage pipe failed: $(cat "$W/crs.err")"
"$LHD" pass fflop --top fflop_pipe lg:"$W/rs.lg" --emit-dir lg:"$W/rsc.lg" >"$W/pfr.log" 2>&1 \
  || fail "pass fflop of the retry-stage pipe failed: $(cat "$W/pfr.log")"
grep -q "collapsed 2 fluid flop instance" "$W/pfr.log" || fail "the retry stages were not collapsed: $(cat "$W/pfr.log")"
"$LHD" lec --ref lg:"$W/rf.lg" --impl lg:"$W/rs.lg" --top fflop_pipe --set formal.effort=proof \
  --set formal.lec.valid_outputs=r:r_valid --workdir "$W/lwr" --result-json "$W/lecr.json" -q >"$W/lecr.log" 2>&1 \
  || fail "lec of the retry-stage pipe refused: $(cat "$W/lecr.log")"
grep -q '"proven-full"' "$W/lecr.json" || fail "retry-stage pipe != fflop pipe: $(cat "$W/lecr.json")"

# 6b. qRetry straight from a primary input reaches the negedge q enable: that
#     stage is refused (t2_s); t1_s, whose qRetry is t2_s's posedge dinRetry, is not.
sed -e 's/fflop #(.Size(8))/fluid_retry_stage #(.Size(8))/' -e "s/ .clear(1'b0),//" "$V" >"$W/rs_raw.v"
"$LHD" compile "$RC" "$W/fluid_retry_stage.v" "$W/rs_raw.v" --top fflop_pipe --emit-dir lg:"$W/rr.lg" --workdir "$W/wrr" -q 2>/dev/null \
  || fail "compile of the raw retry-stage pipe failed"
"$LHD" pass fflop --top fflop_pipe lg:"$W/rr.lg" --emit-dir lg:"$W/rrc.lg" >"$W/pfrr.log" 2>&1 \
  || fail "pass fflop of the raw retry-stage pipe failed: $(cat "$W/pfrr.log")"
grep -q "collapsed 1 fluid flop instance" "$W/pfrr.log" || fail "expected only t1_s collapsed: $(cat "$W/pfrr.log")"
grep -q "'t2_s'.*sampled away from the posedge" "$W/pfrr.log" || fail "t2_s refused without the input reason: $(cat "$W/pfrr.log")"

# 6c. A mutant retry stage (q always reloads) is refuted, not collapsed.
sed -e 's/q_enable <= !c1;/q_enable <= 1;/' "$W/fluid_retry_stage.v" >"$W/fluid_retry_bug.v"
cmp -s "$W/fluid_retry_stage.v" "$W/fluid_retry_bug.v" && fail "the retry-stage mutant edit did not apply"
"$LHD" compile "$RC" "$W/fluid_retry_bug.v" "$W/rpipe_rs.v" --top fflop_pipe --emit-dir lg:"$W/rb.lg" --workdir "$W/wrb" -q 2>/dev/null \
  || fail "compile of the retry-stage mutant failed"
"$LHD" pass fflop --top fflop_pipe lg:"$W/rb.lg" --emit-dir lg:"$W/rbc.lg" >"$W/pfrb.log" 2>&1 \
  || fail "pass fflop of the retry-stage mutant failed: $(cat "$W/pfrb.log")"
grep -q "collapsed 0 fluid flop instance" "$W/pfrb.log" || fail "the retry-stage mutant was collapsed: $(cat "$W/pfrb.log")"

# 6d. The latch build of the same stage (latch pairs for shadowValid and
#     qValid, a low-transparent q_enable latch read by the negedge q) is a fluid
#     flop too: collapsed, and the pipe proves against the fflop pipe.
grep -v '^.define FLOP_RETRY_USE_FLOPS' "$W/fluid_retry_stage.v" >"$W/fluid_latch_stage.v"
grep -q "always_latch" "$W/fluid_latch_stage.v" || fail "the latch build has no latch"
"$LHD" compile "$RC" "$W/fluid_latch_stage.v" "$W/rpipe_rs.v" --top fflop_pipe --emit-dir lg:"$W/rl.lg" --workdir "$W/wrl" -q 2>/dev/null \
  || fail "compile of the latch retry stage failed"
"$LHD" pass fflop --top fflop_pipe lg:"$W/rl.lg" --emit-dir lg:"$W/rlc.lg" >"$W/pfrl.log" 2>&1 \
  || fail "pass fflop of the latch retry stage failed: $(cat "$W/pfrl.log")"
grep -q "collapsed 2 fluid flop instance" "$W/pfrl.log" || fail "the latch retry stages were not collapsed: $(cat "$W/pfrl.log")"
"$LHD" lec --ref lg:"$W/rf.lg" --impl lg:"$W/rl.lg" --top fflop_pipe --set formal.effort=proof \
  --set formal.lec.valid_outputs=r:r_valid --workdir "$W/lwl" --result-json "$W/lecl.json" -q >"$W/lecl.log" 2>&1 \
  || fail "lec of the latch retry-stage pipe refused: $(cat "$W/lecl.log")"
grep -q '"proven-full"' "$W/lecl.json" || fail "latch retry-stage pipe != fflop pipe: $(cat "$W/lecl.json")"

# 6e. The same mutant in the latch build is refused.
sed -e 's/q_enable <= !c1;/q_enable <= 1;/' "$W/fluid_latch_stage.v" >"$W/fluid_latch_bug.v"
cmp -s "$W/fluid_latch_stage.v" "$W/fluid_latch_bug.v" && fail "the latch mutant edit did not apply"
"$LHD" compile "$RC" "$W/fluid_latch_bug.v" "$W/rpipe_rs.v" --top fflop_pipe --emit-dir lg:"$W/rlb.lg" --workdir "$W/wrlb" -q 2>/dev/null \
  || fail "compile of the latch mutant failed"
"$LHD" pass fflop --top fflop_pipe lg:"$W/rlb.lg" --emit-dir lg:"$W/rlbc.lg" >"$W/pfrlb.log" 2>&1 \
  || fail "pass fflop of the latch mutant failed: $(cat "$W/pfrlb.log")"
grep -q "collapsed 0 fluid flop instance" "$W/pfrlb.log" || fail "the latch mutant was collapsed: $(cat "$W/pfrlb.log")"

# 7. Post-synthesis: the retry-stage pipe synthesized to library cells keeps
#    each stage as an instance of DFF/INV cells (the negedge q is a DFF behind
#    an inverter). lhd lec flattens that body from the --lib cell models, checks
#    it against fflop.v like the RTL stage, and the netlist proves against the
#    fflop.v RTL pipe.
LIB=inou/prp/tests/abc/test.lib
# The stage is smaller than the reuse threshold (pass.color.reuse_min_ge, default 64 GE) and still keeps its
# definition: a fluid flop is always reused. Dissolved, the stages would have no instance boundary for lhd lec to
# prove against fflop.v, and the flat pipes are not cycle-equivalent.
"$LHD" synth "$RC" "$W/fluid_retry_stage.v" "$W/rpipe_rs.v" --top fflop_pipe --emit-dir lg:"$W/net" \
  --set synth.liberty="$LIB" --workdir "$W/ws" -q 2>"$W/syn.err" || fail "synth of the retry-stage pipe failed: $(cat "$W/syn.err")"
"$LHD" pass liberty gensim "$LIB" --emit-dir lg:"$W/models" --workdir "$W/wm" -q 2>/dev/null || fail "liberty gensim failed"
# Semdiff cannot verify a mapped stage from its bodyless cell declarations.
# Keep the raw RTL stage too so both sides expose the same state.
"$LHD" pass semdiff --ref lg:"$W/rs.lg" --impl lg:"$W/net" --lib lg:"$W/models" --top fflop_pipe --stats \
  --workdir "$W/sdnet" >"$W/sdnet.log" 2>&1 || fail "mapped semdiff failed: $(cat "$W/sdnet.log")"
grep -q "collapsed 0 fluid flop instance" "$W/sdnet.log" || fail "one-sided fluid flop collapse: $(cat "$W/sdnet.log")"
grep -Eq "registers ref [1-9][0-9]*/[1-9][0-9]* paired \(100.0%\)" "$W/sdnet.log" || fail "lost mapped retry-stage state: $(cat "$W/sdnet.log")"
"$LHD" lec --ref lg:"$W/rf.lg" --impl lg:"$W/net" --lib lg:"$W/models" --top fflop_pipe --set formal.effort=proof \
  --set formal.lec.valid_outputs=r:r_valid --workdir "$W/lwnet" --result-json "$W/lecnet.json" -q >"$W/lecnet.log" 2>&1 \
  || fail "lec of the retry-stage netlist refused: $(cat "$W/lecnet.log")"
grep -q '"proven-full"' "$W/lecnet.json" || fail "retry-stage netlist != fflop pipe: $(cat "$W/lecnet.json")"

echo "PASS: lhd_fflop_test"
