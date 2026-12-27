#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# formal.retry=own: after an edit inside a child that the parent's proof only
# sees as a box, a parent that already timed out at this budget is not solved
# again (the default solves it again: every ancestor's digest changed).
#
#   1. the same edit on both sides of the leaf: own skips the top, the default
#      does not
# It must not skip more than that, and never turn a timeout into a proof:
#   2. an edit of the top itself is attempted again
#   3. a leaf edited on ONE side is refuted and its parent is attempted with the
#      leaf inlined: no PROVEN, and no skip of that attempt
#   4. an unknown policy word is a usage error
#   5. a parent that absorbs a refuted child: its confirmation also reads the
#      boxed children flat, and one that does not settle makes the design
#      REFUTED. After an edit that makes it provable, an old timeout must not
#      answer it: that would refute an equivalent design.

set -u
LHD=./bazel-bin/lhd/lhd
if [ ! -x "$LHD" ]; then
  if [ -x ./lhd/lhd ]; then LHD=./lhd/lhd; else
    echo "FAIL: could not find the lhd binary in $(pwd)"; exit 1; fi
fi
W="${TEST_TMPDIR:-/tmp/lec_retry_own_$$}"; mkdir -p "$W"; fail=0

# gen NAME PRODUCT LEAF TOPXOR: the top holds a masked multiply reassociation no
# small budget proves (see lec_budget_test.sh), next to an easy leaf.
gen() {
  cat > "$W/$1.v" <<EOF
module leaf(input [7:0] a, output [7:0] y);
  assign y = $3;
endmodule
module top(input [15:0] a, input [15:0] b, input [15:0] c, output [15:0] z, output [7:0] y);
  assign z = (($2) & 16'hF0F0) ^ 16'd$4;
  leaf u(.a(a[7:0]), .y(y));
endmodule
EOF
  "$LHD" compile "$W/$1.v" --top top --emit-dir "lg:$W/$1" --workdir "$W/c_$1" > "$W/$1.log" 2>&1 || {
    echo "FAIL: compile $1"; tail -3 "$W/$1.log"; exit 1; }
}
R='(a*b)*c' I='a*(b*c)'
gen ref0 "$R" 'a + 8'"'"'d3' 0; gen impl0 "$I" 'a + 8'"'"'d3' 0  # the design
gen ref1 "$R" 'a ^ 8'"'"'d5' 0; gen impl1 "$I" 'a ^ 8'"'"'d5' 0  # the leaf edited on both sides
gen ref2 "$R" 'a + 8'"'"'d3' 1; gen impl2 "$I" 'a + 8'"'"'d3' 1  # the top edited on both sides

run() {  # WORKDIR REF IMPL [more]; sets OUT RC
  local wd=$1 ref=$2 impl=$3; shift 3
  OUT=$("$LHD" --set lhd.jobs=1 lec --ref "lg:$W/$ref" --impl "lg:$W/$impl" --top top --workdir "$W/$wd" --set formal.effort=proof \
    --set formal.engine=ind --set formal.work_budget=1 --set formal.simfail_run=false "$@" 2>&1); RC=$?
}
say() { if [ "$1" = 0 ]; then echo "ok: $2"; else echo "FAIL: $2"; echo "$OUT" | grep "^lec" | tail -5; fail=1; fi; }
top_word() { echo "$OUT" | grep -oE "^lec: '[^']*' [A-Z]+-[a-z]+" | tail -1 | sed 's/.* //'; }
skipped_top() { echo "$OUT" | grep -q "lec\[hier\]: 'top' TIMEOUT-budget (skipped: known timeout"; }
tried_top() { echo "$OUT" | grep -qE "lec\[hier\]: 'top' (TIMEOUT|REFUTED|PROVEN) \("; }

run wd ref0 impl0 --set formal.retry=own
[ "$(top_word)" = TIMEOUT-budget ] && tried_top; say $? "the first run attempts the top"
cp -r "$W/wd" "$W/wd_changed"; cp -r "$W/wd" "$W/wd_top"; cp -r "$W/wd" "$W/wd_bad"

run wd ref1 impl1 --set formal.retry=own
[ "$(top_word)" = TIMEOUT-budget ] && skipped_top && ! tried_top && echo "$OUT" | grep -q "only its boxed children changed"
say $? "own: a leaf edit does not solve the top again"
run wd_changed ref1 impl1
[ "$(top_word)" = TIMEOUT-budget ] && tried_top; say $? "the default solves the top again"

run wd_top ref2 impl2 --set formal.retry=own
[ "$(top_word)" = TIMEOUT-budget ] && tried_top && ! skipped_top; say $? "own: an edit of the top is attempted"

run wd_bad ref0 impl1 --set formal.retry=own
echo "$OUT" | grep -q "lec\[hier\]: 'leaf' REFUTED" && tried_top && ! echo "$OUT" | grep -qE "^lec: '[^']*' PROVEN"
say $? "own: a leaf that differs is refuted and its parent attempted with it inlined"

run wd_bad ref0 impl0 --set formal.retry=sometimes
[ "$RC" != 0 ] && echo "$OUT" | grep -q "formal.retry expects changed|own|all"; say $? "an unknown policy is refused"

# The leaf differs only when b=1, which `rare` never drives: first behind a hard
# multiply reassociation, then (the same edit on both sides) for an easy reason.
rare() {  # NAME LEAFOP B
  cat > "$W/$1.v" <<EOF
module leaf(input a, input b, output y); assign y = a $2 b; endmodule
module rare(input [15:0] m, input [15:0] n, input [15:0] k, output b); assign b = $3; endmodule
module top(input clk, input a, input [15:0] m, input [15:0] n, input [15:0] k, output reg y);
  wire b, w;
  rare r(.m(m), .n(n), .k(k), .b(b));
  leaf u(.a(a), .b(b), .y(w));
  always @(posedge clk) y <= w;
endmodule
EOF
  "$LHD" compile "$W/$1.v" --top top --emit-dir "lg:$W/$1" --workdir "$W/c_$1" > "$W/$1.log" 2>&1 || {
    echo "FAIL: compile $1"; tail -3 "$W/$1.log"; exit 1; }
}
HARD="(((m*n)*k) & 16'hF0F0) != ((m*(n*k)) & 16'hF0F0)" EASY="(m[1:0] == 2'd3) && (m[0] == 1'b0) && (n == k)"
rare hard_ref '^' "$HARD"; rare hard_impl '|' "$HARD"; rare easy_ref '^' "$EASY"; rare easy_impl '|' "$EASY"
absorb() {  # REF IMPL; sets OUT
  OUT=$("$LHD" --set lhd.jobs=1 lec --ref "lg:$W/$1" --impl "lg:$W/$2" --top top --workdir "$W/wd_absorb" --set formal.effort=proof \
    --set formal.engine=bmc --set formal.work_budget=12 --set formal.lec.confirm_work=1 --set formal.simfail_run=false --set formal.retry=own 2>&1)
}
absorb hard_ref hard_impl
tried_top && echo "$OUT" | grep -q "BLOCK REFUTATION 'leaf' stands" && grep -q '"cause": "timeout-budget"' "$W/wd_absorb/formal_cache.json"
say $? "the hard confirmation does not settle and is a known timeout"
absorb easy_ref easy_impl
! skipped_top && [[ "$(top_word)" = PROVEN-* ]]; say $? "own: a confirmation of a refuted leaf is attempted again for new boxed children"
exit $fail
