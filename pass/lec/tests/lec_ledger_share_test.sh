#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# The known-timeout ledger of formal_cache.json and definitions that only had a
# share of the budget: one below the top gets half of what is left of
# formal.work_budget, and the in-context attempt that follows gets the rest. The
# ledger used to record that share, so a rerun, whose cache frees the budget,
# solved the same hopeless definitions again.
#
#   1. cold: the child times out on its half, then the top with it inlined
#   2. unchanged rerun: nothing is solved again
#   3. formal.retry=all and a larger budget attempt the child again
# No leg may say more than TIMEOUT-budget.

set -u
LHD=./bazel-bin/lhd/lhd
if [ ! -x "$LHD" ]; then
  if [ -x ./lhd/lhd ]; then LHD=./lhd/lhd; else
    echo "FAIL: could not find the lhd binary in $(pwd)"; exit 1; fi
fi
W="${TEST_TMPDIR:-/tmp/lec_ledger_share_$$}"; mkdir -p "$W"; fail=0

# A masked multiply reassociation: equivalent, and far beyond these budgets
# (see lec_budget_test.sh for why the mask keeps it hard).
gen() {
  cat > "$W/$1.v" <<EOF
module mul3(input [15:0] a, input [15:0] b, input [15:0] c, output [15:0] z);
  assign z = ($2) & 16'hF0F0;
endmodule
module top(input clk, input [15:0] a, input [15:0] b, input [15:0] c, output reg [15:0] q);
  wire [15:0] z;
  mul3 u(.a(a), .b(b), .c(c), .z(z));
  always @(posedge clk) q <= z;
endmodule
EOF
  "$LHD" compile "$W/$1.v" --top top --emit-dir "lg:$W/$1" --workdir "$W/c_$1" > "$W/$1.log" 2>&1 || {
    echo "FAIL: compile $1"; tail -3 "$W/$1.log"; exit 1; }
}
gen ref '(a*b)*c'
gen impl 'a*(b*c)'

run() {  # $1 = formal.work_budget, then more options; sets OUT
  local budget=$1; shift
  OUT=$("$LHD" --set lhd.jobs=1 lec --ref "lg:$W/ref" --impl "lg:$W/impl" --top top --workdir "$W/wd" --set formal.effort=proof \
    --set formal.engine=ind --set formal.work_budget=$budget "$@" 2>&1)
  if ! echo "$OUT" | grep -qE "^lec: '[^']*top' TIMEOUT-budget"; then
    echo "FAIL: budget $budget: want TIMEOUT-budget"; echo "$OUT" | grep "^lec" | tail -4; fail=1
  fi
}
skipped() { echo "$OUT" | grep -q "lec\[hier\]: '$1' TIMEOUT-budget (skipped: known timeout"; }
tried() { echo "$OUT" | grep -q "lec\[hier\]: '$1' TIMEOUT ("; }

check() { if [ "$1" = 0 ]; then echo "ok: $2"; else echo "FAIL: $2"; echo "$OUT" | grep "^lec" | tail -8; fail=1; fi; }
run 2
tried mul3 && ! skipped mul3; check $? "the cold run attempts the child"
cp -r "$W/wd" "$W/wd_cold"
run 2
skipped mul3 && skipped top && ! tried mul3 && ! tried top; check $? "an unchanged rerun solves no known timeout again"
run 2 --set formal.retry=all
tried mul3 && ! skipped mul3; check $? "formal.retry=all attempts the child again"
rm -rf "$W/wd"; cp -r "$W/wd_cold" "$W/wd"
run 4
tried mul3 && ! skipped mul3; check $? "a larger budget attempts the child again"
exit $fail
