#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# Reset-phase separation (formal.phase) for the BMC engine. Two sequential pairs
# whose verdict DIFFERS by phase prove the gating is real:
#   pair A (+1 vs +2 counter, same reset value): equivalent ONLY under reset.
#   pair B (y = rst ? <diff const> : data):      equivalent ONLY while running.
# We assert the exact verdict per phase.

set -u

LHD=./bazel-bin/lhd/lhd

if [ ! -x "$LHD" ]; then
  if [ -x ./lhd/lhd ]; then LHD=./lhd/lhd; else
    echo "FAIL: could not find the lhd binary in $(pwd)"; exit 1; fi
fi

WORK="${TEST_TMPDIR:-/tmp/lecphase}"
mkdir -p "$WORK"
fail=0

# ---- pair A: +1 vs +2 counter, both reset to 0 -----------------------------
cat > "$WORK/a1.v" <<'EOF'
module cnt(input clk, input rst, output reg [3:0] q);
  always @(posedge clk) if (rst) q <= 4'd0; else q <= q + 4'd1;
endmodule
EOF
cat > "$WORK/a2.v" <<'EOF'
module cnt(input clk, input rst, output reg [3:0] q);
  always @(posedge clk) if (rst) q <= 4'd0; else q <= q + 4'd2;
endmodule
EOF

# ---- pair B: combinational reset-forced output, identical when running -----
cat > "$WORK/b1.v" <<'EOF'
module dut(input clk, input rst, input [7:0] data, output [7:0] y);
  assign y = rst ? 8'hAA : data;
endmodule
EOF
cat > "$WORK/b2.v" <<'EOF'
module dut(input clk, input rst, input [7:0] data, output [7:0] y);
  assign y = rst ? 8'h00 : data;
endmodule
EOF

compile() {  # $1=src $2=lgdir $3=top
  $LHD compile "$WORK/$1" --top "$3" --emit-dir "lg:$WORK/$2" --workdir "$WORK/w_$2" >/dev/null 2>&1 \
    || { echo "FAIL: compile $1"; exit 1; }
}
compile a1.v a1_lg cnt
compile a2.v a2_lg cnt
compile b1.v b1_lg dut
compile b2.v b2_lg dut

# final_word: the verdict word of the FINAL top-level `lec: '<top>' <WORD>` line
# (pass/lec/property_types.hpp: PROVEN-full, PROVEN-bounded(n), TIMEOUT-budget,
# REFUTED-cex, REFUTED-unchecked, ...); empty when the run printed none.
final_word() {
  grep -aE "^lec: '[^']+' " | grep -oE " (PROVEN-full|PROVEN-bounded\([0-9]+\)|TESTED-sampled\([0-9]+\)|TIMEOUT-(budget|memory)|REFUTED-(cex|interface|unsupported|unchecked|vacuous|unexplained))( |$)" | tail -1 | tr -d ' '
}
# verdict $impl $ref $top $phase  -> echoes PROVEN (full or bounded) | the final verdict word
verdict() {
  phase_args=()
  [ "$4" = "after_reset" ] || phase_args=(${phase_args[@]+"${phase_args[@]}"})
  $LHD lec --set formal.effort=proof --impl "lg:$WORK/$1" --ref "lg:$WORK/$2" --top "$3" \
       --set formal.lec.hier=false --set formal.engine=bmc --set formal.bound=8 --set "formal.phase=$4" \
       --workdir "$WORK/q_${3}_$4_$$_$RANDOM" 2>&1 \
    | final_word \
    | sed -E "s/^PROVEN-(full|bounded\\([0-9]+\\))$/PROVEN/"   # a bounded proof is a pass; this test is about phase mechanics, not depth
}

expect() {  # $1=label $2=got $3=want
  if [ "$2" != "$3" ]; then echo "FAIL: $1 -> got '$2', want '$3'"; fail=1
  else echo "ok: $1 -> $2"; fi
}

# pair A: equivalent only during reset
expect "A just_reset"  "$(verdict a2_lg a1_lg cnt just_reset)"  "PROVEN"
expect "A after_reset" "$(verdict a2_lg a1_lg cnt after_reset)" "REFUTED-cex"

# pair B: equivalent only while running (after reset)
expect "B just_reset"  "$(verdict b2_lg b1_lg dut just_reset)"  "REFUTED-cex"
expect "B after_reset" "$(verdict b2_lg b1_lg dut after_reset)" "PROVEN"

# `full` = just_reset AND after_reset: each pair fails one stage, so full REFUTES both;
# a design compared against itself is equivalent in BOTH stages, so full PROVES it.
expect "A full"      "$(verdict a2_lg a1_lg cnt full)" "REFUTED-cex"
expect "B full"      "$(verdict b2_lg b1_lg dut full)" "REFUTED-cex"
expect "self full"   "$(verdict a1_lg a1_lg cnt full)" "PROVEN"

# ---- pair C: slang -> Pyrope latch round trip ------------------------------
# The high-phase latch captures an enable used LIVE by the low-phase latch.
# The data arm is a genuine mux/concat value, not Q feedback. The phase encoder
# used to peel that mux as though it were an ICG hold arm and then sample the
# live enable one half-period late, refuting the writer's equivalent Pyrope.
cat > "$WORK/c.v" <<'EOF'
module latch_child(input logic clock, input logic d, output logic q);
  always_latch if (!clock) q = d;
endmodule

module latch_pair(
  input logic clock,
  input logic en,
  input logic [31:0] d,
  output logic [64:0] q,
  output logic child_q
);
  logic en_l;
  logic [64:0] q_l;
  latch_child u_child(.clock(clock), .d(d[0]), .q(child_q));
  always_latch if (clock) en_l = en;
  always_latch if (!clock && en_l) q_l = {{33{d[31]}}, d};
  assign q = q_l;
endmodule
EOF

if ! $LHD compile "$WORK/c.v" --reader slang --top latch_pair \
       --emit-dir "lg:$WORK/c_ref_lg" --emit-dir "pyrope:$WORK/c_prp" --workdir "$WORK/w_c_emit" >/dev/null 2>&1; then
  echo "FAIL: compile/emit latch_pair"; fail=1
elif ! $LHD compile "$WORK/c_prp/latch_pair.prp" --top latch_pair \
       --emit-dir "lg:$WORK/c_impl_lg" --workdir "$WORK/w_c_impl" >/dev/null 2>&1; then
  echo "FAIL: recompile emitted latch_pair Pyrope"; fail=1
else
  c_out=$($LHD lec --set formal.effort=proof --impl "lg:$WORK/c_impl_lg" --ref "lg:$WORK/c_ref_lg" --top latch_pair \
          --set formal.engine=ind --set formal.work_budget=10 --workdir "$WORK/q_c" 2>&1)
  if ! grep -qa "^lec: .* PROVEN-full" <<<"$c_out"; then
    echo "FAIL: latch round trip was not PROVEN-full"; fail=1
  # Pin the EXACT proof arm. BOTH phase arms spell the word "microstep", so
  # matching that alone lets the proof drift between arms with no test turning
  # red. Expected arm here: the COMPOSED-PERIOD one, query.cpp's
  #   "phase-inductive: one composed source period, <n> microsteps"
  # The emitted Pyrope now re-reads to terms syntactically IDENTICAL to the
  # source graph's, so the per-step arm's `at == bt` skip leaves it with no
  # compare point (`step_diffs.empty()` -> step_proven=false) and it hands the
  # period to the composed arm. The per-STEP arm is pinned by pair D below.
  # If this ever lands on a different arm, pin THAT arm's exact spelling --
  # never relax this back to a bare "microstep" match.
  elif ! grep -qa "phase-inductive: one composed source period" <<<"$c_out"; then
    echo "FAIL: latch round trip was not proven on the composed-period phase arm"; fail=1
  else
    echo "ok: latch round trip -> PROVEN-full (composed period)"
  fi
fi

# ---- pair D: two SV spellings of the same 65-bit sign-extended latch --------
# Same phase structure as pair C, but the two sides are built from DIFFERENT
# source expressions, so their state terms are not syntactically equal and the
# proof must compare each scheduled transition: the phase-STEP induction arm.
#
# The other side used to be `65'(signed'(d))`. It no longer differs: the slang
# reader now RECOGNIZES `{{N{v[msb]}}, v}` as a sign extension and lowers it to
# the same `sext` the cast produces (Slang_context::lower_concat_sext), so the
# two terms became syntactically identical and the proof drifted to the
# composed-period arm — the same coverage loss pair C already took. Keep this
# side on a spelling the recognizer deliberately does NOT fold: a CONDITIONAL
# fill is a mux, not a replicated sign bit.
cat > "$WORK/d.v" <<'EOF'
module latch_child(input logic clock, input logic d, output logic q);
  always_latch if (!clock) q = d;
endmodule

module latch_pair(
  input logic clock,
  input logic en,
  input logic [31:0] d,
  output logic [64:0] q,
  output logic child_q
);
  logic en_l;
  logic [64:0] q_l;
  latch_child u_child(.clock(clock), .d(d[0]), .q(child_q));
  always_latch if (clock) en_l = en;
  always_latch if (!clock && en_l) q_l = d[31] ? {33'h1ffffffff, d} : {33'h0, d};
  assign q = q_l;
endmodule
EOF

if ! $LHD compile "$WORK/d.v" --reader slang --top latch_pair \
       --emit-dir "lg:$WORK/d_lg" --workdir "$WORK/w_d" >/dev/null 2>&1; then
  echo "FAIL: compile latch_pair (conditional-fill spelling)"; fail=1
else
  d_out=$($LHD lec --set formal.effort=proof --impl "lg:$WORK/d_lg" --ref "lg:$WORK/c_ref_lg" --top latch_pair \
          --set formal.engine=ind --set formal.work_budget=10 --workdir "$WORK/q_d" 2>&1)
  if ! grep -qa "^lec: .* PROVEN-full" <<<"$d_out"; then
    echo "FAIL: latch spelling pair was not PROVEN-full"; fail=1
  elif ! grep -qa "phase-step induction" <<<"$d_out"; then
    echo "FAIL: latch spelling pair did not exercise phase-step induction"; fail=1
  else
    echo "ok: latch spelling pair -> PROVEN-full (phase-step)"
  fi
fi

# ---- pair E: a name-bridged latch must still be RE-CHECKED ------------------
# The impl holds the ref latch `g` one hierarchy level down (`DLX g(...)` with
# its latch `l`, or a flat `\g.l`), which core/bus_name reads as the cell state
# of register `g`: the bit-blast bridge TIES the impl's current state to the
# ref's. The composed-period arm used to leave the two next states unmatched
# (`nxt:g` ref-only, `nxt:g_l` impl-only) and excuse them as unobservable
# one-sided state, so it assumed g == g.l, compared qg (equal by
# construction), never re-checked g' == g.l', and PROVED a ref `g = ~d`
# against an impl `g = d`. The fold now compares the tied next states; an
# unmatched tied key keeps the verdict open.
cat > "$WORK/e_ref_ok.v" <<'EOF'
module e_gated(input clk, input en, input d, output qg);
  logic en_l;
  always_latch if (!clk) en_l = en;
  wire gclk = clk & en_l;
  logic g;
  always_latch if (gclk) g = d;
  assign qg = g;
endmodule
EOF
sed 's/g = d;/g = ~d;/' "$WORK/e_ref_ok.v" > "$WORK/e_ref_bad.v"
cat > "$WORK/e_hier.v" <<'EOF'
module e_dlx(input D, input GATE, output Q);
  reg l;
  always_latch if (GATE) l = D;
  assign Q = l;
endmodule
module e_gated(input clk, input en, input d, output qg);
  logic en_l;
  always_latch if (!clk) en_l = en;
  wire gclk = clk & en_l;
  e_dlx g(.D(d), .GATE(gclk), .Q(qg));
endmodule
EOF
cat > "$WORK/e_flat.v" <<'EOF'
module e_gated(input clk, input en, input d, output qg);
  logic en_l;
  always_latch if (!clk) en_l = en;
  wire gclk = clk & en_l;
  logic \g.l ;
  always_latch if (gclk) \g.l = d;
  assign qg = \g.l ;
endmodule
EOF
# everdict <impl> <ref> <tag> [extra --set args] -> the final verdict word, with a
# forced engine's undecided answers (TIMEOUT-*, REFUTED-unchecked) folded to UNDECIDED
everdict() {
  local impl=$1 ref=$2 tag=$3
  shift 3
  $LHD lec --set formal.effort=proof --impl "$WORK/$impl" --ref "$WORK/$ref" --top e_gated --set formal.simfail_run=false "$@" \
       --workdir "$WORK/q_e_$tag" 2>&1 \
    | final_word | sed -E 's/^(TIMEOUT-(budget|memory)|REFUTED-unchecked)$/UNDECIDED/'
}
for s in hier flat; do
  expect "E $s vs complemented ref (auto)" "$(everdict e_$s.v e_ref_bad.v ${s}_bad)" "REFUTED-cex"
  expect "E $s vs equal ref (auto)" "$(everdict e_$s.v e_ref_ok.v ${s}_ok)" "PROVEN-full"
done
# The induction arm alone (semdiff off, no BMC): the complemented pair must
# stay open, and the equal pair must prove through the compared bridge.
e_ind=(--set formal.engine=ind --set formal.semdiff=off --set formal.work_budget=10)
expect "E hier vs complemented ref (ind)" "$(everdict e_hier.v e_ref_bad.v hier_bad_ind "${e_ind[@]}")" "UNDECIDED"
expect "E flat vs complemented ref (ind)" "$(everdict e_flat.v e_ref_bad.v flat_bad_ind "${e_ind[@]}")" "UNDECIDED"
expect "E hier vs equal ref (ind)" "$(everdict e_hier.v e_ref_ok.v hier_ok_ind "${e_ind[@]}")" "PROVEN-full"

# ---- pair F: the implementation lost the register's reset, blocks its writes
# during reset and powers on at the reset value. Only a reset asserted AFTER a
# write shows it: the bounded window holds the reset released, so that is what
# formal.lec.second_reset adds (by itself under formal.phase=full, which asks
# about the reset). The partial write keeps induction open.
f_mod() {  # $1=module $2=reset arm $3=declaration
  cat <<EOF
module $1(input clk, input rst_n, input we, input wa, input [3:0] wd, output [7:0] q);
  $3
  assign q = m;
  always @(posedge clk) $2
endmodule
EOF
}
f_ok='if (!rst_n) m <= 8'"'"'hAA; else if (we) m[wa*4 +: 4] <= wd;'
f_lost='if (we && rst_n) m[wa*4 +: 4] <= wd;'
f_mod f_reg "$f_ok" 'reg [7:0] m;' > "$WORK/f_ref.v"
f_mod f_reg "$f_lost" "reg [7:0] m = 8'hAA;" > "$WORK/f_lost.v"
# The same register, stored complemented: equal, whatever the reset does.
f_mod f_reg 'if (!rst_n) n <= 8'"'"'h55; else if (we) n[wa*4 +: 4] <= ~wd;' 'reg [7:0] n; wire [7:0] m = ~n;' > "$WORK/f_inv.v"
# ...and with the register one level down, where the parent also resets it (`rst_n & ~clr`).
f_top() {
  cat <<'EOF'
module f_top(input clk, input rst_n, input clr, input we, input wa, input [3:0] wd, output [7:0] q);
  f_reg u(.clk(clk), .rst_n(rst_n & ~clr), .we(we), .wa(wa), .wd(wd), .q(q));
endmodule
EOF
}
for s in ref lost inv; do (cat "$WORK/f_$s.v"; f_top) > "$WORK/f_h$s.v"; done
# frun <impl> <ref> <top> [--set args] -> the run's log in $WORK/f.log, its final verdict word on stdout
frun() {
  local impl=$1 ref=$2 top=$3
  shift 3
  $LHD lec --set formal.effort=proof --set formal.simfail_run=false --impl "$WORK/$impl" --ref "$WORK/$ref" --top "$top" "$@" > "$WORK/f.log" 2>&1
  final_word < "$WORK/f.log"
}
f_bmc=(--set formal.engine=bmc)
expect "F lost reset, released once" "$(frun f_lost.v f_ref.v f_reg)" "PROVEN-bounded(6)"
grep -q "a second reset and deeper cycles are not checked" "$WORK/f.log" || { echo "FAIL: F the headline hides the second reset"; fail=1; }
expect "F lost reset, second reset" "$(frun f_lost.v f_ref.v f_reg --set formal.lec.second_reset=true)" "REFUTED-cex"
expect "F equal pair, second reset" "$(frun f_inv.v f_ref.v f_reg "${f_bmc[@]}" --set formal.lec.second_reset=true)" "PROVEN-bounded(6)"
grep -q "; deeper cycles are not checked" "$WORK/f.log" || { echo "FAIL: F the headline still excludes a second reset"; fail=1; }
# phase=full checks a second reset without being asked; it can still be turned off.
f_full=(--set formal.phase=full)
expect "F lost reset, full" "$(frun f_lost.v f_ref.v f_reg "${f_full[@]}")" "REFUTED-cex"
expect "F lost reset, full without a second reset" "$(frun f_lost.v f_ref.v f_reg "${f_full[@]}" --set formal.lec.second_reset=false)" "PROVEN-bounded(6)"
grep -q "a second reset and deeper cycles are not checked" "$WORK/f.log" || { echo "FAIL: F full hides the second reset"; fail=1; }
expect "F equal pair, full" "$(frun f_inv.v f_ref.v f_reg "${f_bmc[@]}" "${f_full[@]}")" "PROVEN-bounded(6)"
grep -q "; deeper cycles are not checked" "$WORK/f.log" || { echo "FAIL: F full still excludes a second reset"; fail=1; }
# Without state the window is still one with the reset released, never PROVEN-full.
expect "B forced bmc" "$(frun b2.v b1.v dut "${f_bmc[@]}")" "PROVEN-bounded(6)"
expect "B forced bmc, second reset" "$(frun b2.v b1.v dut "${f_bmc[@]}" --set formal.lec.second_reset=true)" "REFUTED-cex"
# A definition proven alone may not assume a computed reset stays released.
expect "F lost reset under a computed reset" "$(frun f_hlost.v f_href.v f_top)" "REFUTED-cex"
expect "F equal pair under a computed reset" "$(frun f_hinv.v f_href.v f_top "${f_bmc[@]}")" "PROVEN-bounded(6)"

# ---- pairs G, H, I: the same lost reset where the second reset is harder to see.
# Every design holds the register of pair F behind `rst`; g_pair writes <tag>_ref.v,
# <tag>_eq.v (stored complemented) and <tag>_lost.v around the other logic of the design.
g_pair() {  # $1=tag $2=output ports $3=other logic (reads m) $4=reset edge of the register
  local ports="input clk, input rst, input we, input wa, input [3:0] wd, output [7:0] q"
  local arm="else if (we)"
  { echo "module g_top($ports$2);"; echo "  reg [7:0] m;"; echo "$3"
    echo "  always @(posedge clk$4) if (rst) m <= 8'hAA; $arm m[wa*4 +: 4] <= wd;"; echo "endmodule"; } > "$WORK/$1_ref.v"
  { echo "module g_top($ports$2);"; echo "  reg [7:0] n; wire [7:0] m = ~n;"; echo "$3"
    echo "  always @(posedge clk$4) if (rst) n <= 8'h55; $arm n[wa*4 +: 4] <= ~wd;"; echo "endmodule"; } > "$WORK/$1_eq.v"
  { echo "module g_top($ports$2);"; echo "  reg [7:0] m = 8'hAA;"; echo "$3"
    echo "  always @(posedge clk) if (we && !rst) m[wa*4 +: 4] <= wd;"; echo "endmodule"; } > "$WORK/$1_lost.v"
}
# G: five stages between the register and the output. The loss reaches it only in
# the steps after the second reset.
g_pair g "" "  reg [7:0] p1, p2, p3, p4, p5; assign q = p5;
  always @(posedge clk) begin p1 <= m; p2 <= p1; p3 <= p2; p4 <= p3; p5 <= p4; end" ""
expect "G lost reset behind a pipeline" "$(frun g_lost.v g_ref.v g_top "${f_full[@]}")" "REFUTED-cex"
expect "G equal pair behind a pipeline" "$(frun g_eq.v g_ref.v g_top "${f_bmc[@]}" "${f_full[@]}")" "PROVEN-bounded(6)"
# H: latches that close on the edge a flop samples keep the phase schedule, and
# the reset is asynchronous.
h_logic="  reg [2:0] ll, hl, r, f; assign q = m; assign a = r; assign b = f;
  always_latch if (!clk) ll <= wd[2:0];
  always_latch if (clk) hl <= wd[3:1];
  always_ff @(posedge clk) r <= ll;
  always_ff @(negedge clk) f <= hl;"
g_pair h ", output [2:0] a, output [2:0] b" "$h_logic" " or posedge rst"
expect "H lost asynchronous reset, phase schedule" "$(frun h_lost.v h_ref.v g_top "${f_full[@]}")" "REFUTED-cex"
grep -q "phase schedule P=\|under a phase schedule" "$WORK/f.log" || { echo "FAIL: H does not run the phase schedule"; fail=1; }
expect "H equal pair, phase schedule" "$(frun h_eq.v h_ref.v g_top "${f_bmc[@]}" "${f_full[@]}")" "PROVEN-bounded(6)"
# I: the implementation also resets a register that the reference never resets.
# Allowed after the first reset, so the second one may not refute it either.
i_logic() { echo "  reg [7:0] u; assign q = m; assign v = u; always @(posedge clk) $1 if (we) u <= {wd, wd};"; }
g_pair i ", output [7:0] v" "$(i_logic '')" ""
mv "$WORK/i_ref.v" "$WORK/i_keep.v"
g_pair i ", output [7:0] v" "$(i_logic 'if (rst) u <= 0; else')" ""
mv "$WORK/i_keep.v" "$WORK/i_ref.v"
i_on=(--set formal.engine=bmc --set formal.lec.second_reset=true)
expect "I extra reset, equal otherwise" "$(frun i_eq.v i_ref.v g_top "${i_on[@]}")" "PROVEN-bounded(6)"
expect "I extra reset, lost reset" "$(frun i_lost.v i_ref.v g_top "${i_on[@]}")" "REFUTED-cex"

# J: a latch gated by data on one side only. While it is open its readers see the data: it is a register with a bypass
# and not a register with an enable, which is one cycle late.
j_side() {  # $1=file $2=value and state $3=child module, or nothing
  { echo "module j_top(input clk, input en, input [3:0] d, input g, input [3:0] w, output reg [3:0] q, output [3:0] z);"
    echo "  reg e; reg [3:0] d1, l; always @(posedge clk) begin e <= en; d1 <= d; q <= l; end"
    echo "  $2"
    if [ -n "$3" ]; then echo "  j_sub u(.clk(clk), .g(g), .w(w), .z(z));"; else echo "  assign z = w;"; fi
    echo "endmodule"; echo "$3"; } > "$WORK/$1"
}
j_latch="always_latch if (e) l = d1;"
j_flop="reg [3:0] h; always_comb l = e ? d1 : h; always @(posedge clk) h <= l;"
j_late="always_ff @(posedge clk) if (e) l <= d1;"
# Two latches on the two phases of the clock in a child: edge normalization declines and the phase schedule runs.
j_sub="module j_sub(input clk, input g, input [3:0] w, output reg [3:0] z);
  reg [3:0] a, b; always_latch if (!clk & g) a = w; always_latch if (clk) b = a; always @(posedge clk) z <= a ^ b;
endmodule"
for sub in "" "$j_sub"; do
  j_side j_latch.v "$j_latch" "$sub"
  j_side j_flop.v "$j_flop" "$sub"
  j_side j_late.v "$j_late" "$sub"
  how=${sub:+", phase schedule"}
  expect "J latch against its registers$how" "$(frun j_latch.v j_flop.v j_top | sed 's/-.*//')" "PROVEN"
  if [ -n "$sub" ]; then
    grep -q "data-gated latch(es) show their open value" "$WORK/f.log" || { echo "FAIL: J does not run the phase schedule"; fail=1; }
  fi
  expect "J registers against their latch$how" "$(frun j_flop.v j_latch.v j_top | sed 's/-.*//')" "PROVEN"
  expect "J latch against a late register$how" "$(frun j_latch.v j_late.v j_top)" "REFUTED-cex"
  expect "J late register against a latch$how" "$(frun j_late.v j_latch.v j_top)" "REFUTED-cex"
done

if [ $fail -ne 0 ]; then echo "lec_phase_test: FAILED"; exit 1; fi
echo "lec_phase_test: PASSED"
exit 0
