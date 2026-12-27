#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# Which outputs of a definition can reach the top is decided before any proof,
# and its steps count against formal.work_budget. It used to walk the logic
# behind every output of a definition again for each output, so on a wide block
# (xs CtrlBlock, xs Rob) it alone spent the whole budget: no definition got a
# solver step, and an attempt that had no budget is not a known timeout either,
# so every warm run repeated all of it.
#
#   1. a block whose outputs share one long chain, under a budget the per-output
#      walks exceed: the definition only the solver can match still PROVES
# The analysis must stay exact per output of the block, in both directions:
#   1. also holds a real difference upstream (src.q) that only an output nobody
#      reads depends on: it must stay unobserved
#   2. a difference on ONE of the wide block's outputs is REFUTED
#   3. an upstream difference (src.p) that crosses the block is REFUTED
#   4. the difference of 1. with that output read is REFUTED

set -u
LHD=./bazel-bin/lhd/lhd
if [ ! -x "$LHD" ]; then
  if [ -x ./lhd/lhd ]; then LHD=./lhd/lhd; else
    echo "FAIL: could not find the lhd binary in $(pwd)"; exit 1; fi
fi
W="${TEST_TMPDIR:-/tmp/lec_observe_budget_$$}"; mkdir -p "$W"; fail=0

# gen NAME STYLE BAD SPY: `src` drives `wide`, 300 outputs over one 300-long
# chain from input a, and `spy` from input b alone. `odd` and src.q are spelled
# by STYLE (a|b): `odd` equivalently, src.q not. BAD inverts that output of
# `wide`, or src.p (p), or nothing (-1). SPY=read|open connects port `spy`.
gen() {
  python3 - "$@" > "$W/$1.v" <<'PY'
import sys
style, bad, spy = sys.argv[2], sys.argv[3], sys.argv[4] == "read"
N = 300
print("module src(input [7:0] a, input [7:0] b, output [7:0] p, output [7:0] q);")
print("  assign p = a ^ 8'd" + ("16;" if bad == "p" else "0;") + " assign q = " + ("b;" if style == "a" else "~b;"))
print("endmodule")
print("module wide(input clk, input [7:0] a, input [7:0] b, " + ", ".join(f"output y{i}" for i in range(N)) + ", output spy);")
print("  reg [7:0] c0; always @(posedge clk) c0 <= a;")
for i in range(1, N + 1):
    print(f"  wire [7:0] c{i} = (c{i-1} + 8'd{i % 251 + 1}) ^ {{c{i-1}[6:0], c{i-1}[7]}};")
for i in range(N):
    print(f"  assign y{i} = {'~' if str(i) == bad else ''}c{i+1}[{i % 8}];")
print("  assign spy = &b;")
print("endmodule")
print("module odd(input [7:0] a, input [7:0] b, output [7:0] y);")
print("  assign y = " + ("a + b;" if style == "a" else "(a ^ b) + {a[6:0] & b[6:0], 1'b0};"))
print("endmodule")
print(f"module top(input clk, input [7:0] a, input [7:0] b, output [{N-1}:0] y, output [7:0] z, output s);")
print("  wire [7:0] p, q;")
print("  src c(.a(a), .b(b), .p(p), .q(q));")
print("  wide w(.clk(clk), .a(p), .b(q), " + ", ".join(f".y{i}(y[{i}])" for i in range(N)) + ", .spy(" + ("s" if spy else "") + "));")
print("  odd d(.a(a), .b(b), .y(z));")
if not spy:
    print("  assign s = a[0];")
print("endmodule")
PY
  "$LHD" compile "$W/$1.v" --top top --emit-dir "lg:$W/$1" --workdir "$W/c_$1" > "$W/$1.log" 2>&1 || {
    echo "FAIL: compile $1"; tail -3 "$W/$1.log"; exit 1; }
}
gen a_open a -1 open
gen b_open b -1 open
gen b_bad  b 277 open
gen b_src  b p open
gen a_read a -1 read
gen b_read b -1 read

# check WHAT REF IMPL BUDGET WANT: WANT is the verdict word after the top's name.
check() {
  OUT=$("$LHD" lec --ref "lg:$W/$2" --impl "lg:$W/$3" --top top --workdir "$W/wd_$2_$3" --set formal.effort=proof --set formal.work_budget=$4 \
    --set formal.simfail_run=false 2>&1)
  if echo "$OUT" | grep -qE "^lec: '[^']*top' $5"; then
    echo "ok: $1"
  else
    echo "FAIL: $1 (want $5)"; echo "$OUT" | grep -E "^lec(\[hier\])?:" | tail -5; fail=1
  fi
}
check "a wide block leaves the budget to the proofs" a_open b_open 1 PROVEN-full
if ! echo "$OUT" | grep -q "lec\[hier\]: 'odd' PROVEN"; then echo "FAIL: 'odd' was not proven by the solver"; fail=1; fi
check "a difference on one wide output is refuted" a_open b_bad 120 REFUTED
check "a difference that crosses the wide block is refuted" a_open b_src 120 REFUTED
check "a difference on a read port is refuted" a_read b_read 120 REFUTED
exit $fail
