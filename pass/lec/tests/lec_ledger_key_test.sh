#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# Which attempt a known timeout of formal_cache.json stands for. A run may skip
# an attempt only for a timeout of the same question; each sequence below used to
# be answered from another one, so a design that differs stayed undecided, or an
# equivalent one was refuted.
#
#   absorb    the in-context confirmation of a refuted child, cut short in a
#             small budget, must not answer a run with a larger one
#   flatchild a parent whose last attempt read its child flat depends on the
#             child: after an edit of the child it is attempted again
#   starved   a parent that got no real share of the budget (its children took
#             it) is attempted again once the children are easy
#   forget    a verdict erases the timeout: no later run skips it
#   flat      formal.lec.hier=false is another attempt than the hierarchical one
#   intblast  so is another formal.lec.int_blast

set -u
LHD=./bazel-bin/lhd/lhd
if [ ! -x "$LHD" ]; then
  if [ -x ./lhd/lhd ]; then LHD=./lhd/lhd; else
    echo "FAIL: could not find the lhd binary in $(pwd)"; exit 1; fi
fi
W="${TEST_TMPDIR:-/tmp/lec_ledger_key_$$}"; mkdir -p "$W"

compile() {  # NAME, the design on stdin
  cat > "$W/$1.v"
  "$LHD" compile "$W/$1.v" --top top --emit-dir "lg:$W/$1" --workdir "$W/c_$1" > "$W/$1.log" 2>&1 || {
    echo "FAIL: compile $1"; tail -3 "$W/$1.log"; }
}
# The leaf differs only when b=1, which the top never drives, behind a hard multiply.
absorb() {
  compile "$1" <<EOF
module leaf(input a, input b, input [27:0] p, input [27:0] q, output y);
  wire [55:0] m = p*q;
  assign y = a $2 (b & (m == 56'd72057554846356433) & (p != 1) & (q != 1));
endmodule
module sib(input [15:0] p, input [15:0] q, input [15:0] r, output [9:0] s); assign s = $3; endmodule
module top(input a, input [15:0] m, input [15:0] p, input [15:0] q, input [15:0] r, input [27:0] j, input [27:0] k, output y, output [9:0] s);
  wire b = (m[1:0] == 2'd3) && (m[0] == 1'b0);
  leaf u(.a(a), .b(b), .p(j), .q(k), .y(y));
  sib v(.p(p), .q(q), .r(r), .s(s));
endmodule
EOF
}
# The parents agree only while w is never 8000, which the first leaf hides behind a multiply reassociation.
child() {
  compile "$1" <<EOF
module leaf(input [15:0] p, input [15:0] q, input [15:0] r, output [15:0] w); assign w = $2; endmodule
module top(input [15:0] p, input [15:0] q, input [15:0] r, output [15:0] z);
  wire [15:0] w;
  leaf u(.p(p), .q(q), .r(r), .w(w));
  assign z = $3;
endmodule
EOF
}
# The leaf differs in a way the top shows. The siblings take the budget, until the same edit on both sides makes them easy.
starved() {
  compile "$1" <<EOF
module leaf(input [15:0] p, input [15:0] q, input [15:0] r, output [15:0] w); assign w = $2; endmodule
module sib1(input [57:0] p, input [15:0] q, input [15:0] r, output [57:0] s); assign s = ($3) ^ 58'd1; endmodule
module sib2(input [57:0] p, input [15:0] q, input [15:0] r, output [57:0] s); assign s = ($3) ^ 58'd2; endmodule
module top(input [15:0] p, input [57:0] x, input [15:0] q, input [15:0] r, output [15:0] w, output [57:0] s1, output [57:0] s2);
  wire b = (r[1:0] == 2'd3) && (r[0] == 1'b0);
  wire [57:0] t1, t2;
  assign s1 = t1 & {58{b}};
  assign s2 = t2 & {58{b}};
  leaf u(.p({15'd0, p[0]}), .q(q), .r({15'd0, p[1]}), .w(w));
  sib1 v1(.p(x), .q(q), .r(r), .s(t1));
  sib2 v2(.p(x), .q(q), .r(r), .s(t2));
endmodule
EOF
}
flat() {
  compile "$1" <<EOF
module leaf1(input [15:0] p, input [15:0] q, input [15:0] r, output [15:0] w); assign w = ($2) ^ 16'd1; endmodule
module leaf2(input [15:0] p, input [15:0] q, input [15:0] r, output [15:0] w); assign w = ($2) ^ 16'd2; endmodule
module top(input [15:0] p, input [15:0] q, input [15:0] r, output [15:0] w1, output [15:0] w2);
  leaf1 u1(.p({15'd0, p[0]}), .q(q), .r({15'd0, r[0]}), .w(w1));
  leaf2 u2(.p({15'd0, p[1]}), .q(q), .r({15'd0, r[1]}), .w(w2));
endmodule
EOF
}
mul() {
  compile "$1" <<EOF
module top(input [15:0] p, input [15:0] q, input [15:0] r, output [15:0] s); assign s = $2; endmodule
EOF
}
ONE="((p == 16'd1 && q == 16'h1234) ? 16'h10 : 16'h0)"
SAME="((p*q)*r) & 16'hF0F0" DIFF="((p*(q*r)) ^ $ONE) & 16'hF0F0"
HARD="(((p*q)*r) ^ (p*(q*r))) & 16'hF000" EVERY="(w == 16'h8000) ? 16'h0 : w"
SHIFT='(p>>q[5:0])>>r[4:0]' SHIFTS="p>>({1'b0,q[5:0]}+{2'b0,r[4:0]})"
absorb ar '^' '((p[9:0]*q[9:0])*r[9:0])' &
absorb ai '|' '(p[9:0]*(q[9:0]*r[9:0]))' &
child c1r "$HARD" w &
child c1i "$HARD" "$EVERY" &
child c2r 'p + q' w &
child c2i 'p + q' "$EVERY" &
starved nr "$SAME" "$SHIFT" &
starved ni "$DIFF" "$SHIFTS" &
starved or "$SAME" p &
starved oi "$DIFF" p &
flat qr "$SAME" &
flat qx "$DIFF" &
mul yr '(p*q)*r' &
mul yi 'p*(q*r)' &
wait

run() {  # SEQUENCE STEP REF IMPL BUDGET [options]
  local seq=$1 step=$2 ref=$3 impl=$4 budget=$5 o
  shift 5
  local opts=()
  for o in "$@"; do opts+=(--set "$o"); done
  "$LHD" --set lhd.jobs=1 lec --ref "lg:$W/$ref" --impl "lg:$W/$impl" --top top --workdir "$W/wd_$seq" --set formal.effort=proof \
    --set formal.simfail_run=false --set "formal.work_budget=$budget" ${opts[@]+"${opts[@]}"} > "$W/$seq.$step" 2>&1
}
OFF=formal.lec.int_blast=off
(run absorb 1 ar ai 4; run absorb 2 ar ai 12) &
(run flatchild 1 c1r c1i 1; run flatchild 2 c2r c2i 1) &
(run starved 1 nr ni 4 $OFF; cp -r "$W/wd_starved" "$W/wd_forget"; run starved 2 or oi 4 $OFF
 run forget 1 nr ni 4 $OFF; run forget 2 nr ni 4 $OFF formal.retry=all; run forget 3 nr ni 4 $OFF) &
(run flat 1 qr qx 4 $OFF; run flat 2 qr qx 4 $OFF formal.lec.hier=false) &
(run intblast 1 yr yi 3 $OFF; run intblast 2 yr yi 3) &
wait

fail=0
want() {  # SEQUENCE STEP VERDICT WHAT
  local got
  got=$(grep -oE "^lec: '[^']*' [A-Z]+-[a-z]+" "$W/$1.$2" | tail -1 | sed 's/.* //')
  # shellcheck disable=SC2053
  if [[ "$got" == $3 ]]; then echo "ok: $1: $4 ($got)"; else
    echo "FAIL: $1: $4: got '$got', want '$3'"; grep '^lec' "$W/$1.$2" | tail -5; fail=1; fi
}
want absorb 1 TIMEOUT-budget "the small budget cuts the confirmation short"
want absorb 2 'PROVEN-*' "a larger budget settles it"
want flatchild 1 TIMEOUT-budget "the hard child hides the difference"
want flatchild 2 REFUTED-cex "an edit of the child shows it"
want starved 1 TIMEOUT-budget "the siblings take the budget"
want starved 2 REFUTED-cex "the top is attempted once they are easy"
want forget 1 TIMEOUT-budget "an unchanged rerun stays undecided"
grep -q "'top' TIMEOUT-budget (skipped: known timeout" "$W/forget.1" || { echo "FAIL: forget: the unchanged rerun solved the top again"; fail=1; }
want forget 2 REFUTED-cex "formal.retry=all refutes it"
want forget 3 REFUTED-cex "the next run does not go back to the timeout"
want flat 1 TIMEOUT-budget "the hierarchical run is undecided"
want flat 2 REFUTED-cex "formal.lec.hier=false is attempted"
want intblast 1 TIMEOUT-budget "undecided without int_blast"
want intblast 2 'PROVEN-*' "attempted with int_blast"
exit $fail
