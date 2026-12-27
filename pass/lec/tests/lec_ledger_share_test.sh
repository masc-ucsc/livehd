#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# The known-timeout ledger of formal_cache.json and a definition BELOW the top.
# Such a def only gets half of what is left of formal.work_budget, and the
# ledger records what it had. A warm run used to ask "is there more than that
# now?" with the whole rest of the budget: always yes, so every run solved the
# same hopeless child again.
#
#   1. cold: the child times out on its half and is ledgered
#   2. warm: the child is skipped; the budget it leaves goes to the top's
#      in-context attempt, which had less in the cold run (work still to retry)
#   3. warm again: nothing is left to try
#   4. a larger budget is a larger half: the child must be attempted again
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

run() {  # $1 = formal.work_budget; sets OUT
  OUT=$("$LHD" --set lhd.jobs=1 lec --ref "lg:$W/ref" --impl "lg:$W/impl" --top top --workdir "$W/wd" --set formal.effort=proof \
    --set formal.engine=ind --set formal.work_budget=$1 2>&1)
  if ! echo "$OUT" | grep -qE "^lec: '[^']*top' TIMEOUT-budget"; then
    echo "FAIL: budget $1: want TIMEOUT-budget"; echo "$OUT" | grep "^lec" | tail -4; fail=1
  fi
}
skipped() { echo "$OUT" | grep -q "lec\[hier\]: '$1' TIMEOUT-budget (skipped: known timeout"; }
tried() { echo "$OUT" | grep -q "lec\[hier\]: '$1' TIMEOUT ("; }

run 2
if tried mul3 && ! skipped mul3; then echo "ok: cold run attempts the child"; else echo "FAIL: cold run did not attempt the child"; fail=1; fi
run 2
if skipped mul3; then echo "ok: a child that had its half is not solved again"; else echo "FAIL: warm run solved the known timeout again"; fail=1; fi
if tried top; then echo "ok: the top's attempt got the freed budget"; else echo "FAIL: warm run did not retry the top with the freed budget"; fail=1; fi
run 2
if skipped mul3 && skipped top; then echo "ok: third run solves nothing"; else echo "FAIL: third run solved a known timeout again"; fail=1; fi
run 4
if tried mul3 && ! skipped mul3; then echo "ok: a larger half retries the child"; else echo "FAIL: a larger budget did not retry the child"; fail=1; fi
exit $fail
