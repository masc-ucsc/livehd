#!/usr/bin/env bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
# A latch on a gated-low clock stays open while the gate is off. It can be
# scheduled only when its readers are visible: here they are falling-edge flops
# behind a child block. lec boxes the child, has to notice that it hides the
# readers, and opens that box alone (minion's multiplier control and datapath).
set -u
LHD="${LHD:-lhd/lhd}"
[ -x "$LHD" ] || LHD=./bazel-bin/lhd/lhd
WORK="${TEST_TMPDIR:-$(mktemp -d)}/lec_box_reader"
rm -rf "$WORK"
mkdir -p "$WORK"

design() {  # NAME LATCH_DATA PATH_EXPR
  cat >"$WORK/$1.v" <<SV
module other(input clk, input [3:0] a, output reg [3:0] y);
  always @(negedge clk) y <= a + 4'd3;
endmodule
module path(input clk, input [3:0] p, input [3:0] b, output reg [3:0] q);
  always @(negedge clk) q <= $3;
endmodule
module boxtop(input clk, input en, input [3:0] a, input [3:0] b, output [3:0] q, output [3:0] y);
  reg l;
  reg [3:0] p;
  always_latch if (!clk) l = en;
  wire gclk = clk & l;
  always_latch if (!gclk) p = $2;
  path dp(.clk(clk), .p(p), .b(b), .q(q));
  other o(.clk(clk), .a(a), .y(y));
endmodule
SV
}
design ref "a ^ b" "p + b"
design same "(a | b) & ~(a & b)" "b + p"
design bad_latch "a | b" "p + b"
design bad_path "a ^ b" "p - b"

run() {  # NAME
  "$LHD" lec --impl "verilog:$WORK/$1.v" --ref "verilog:$WORK/ref.v" --top boxtop --set formal.effort=proof --set formal.semdiff=off \
    --set formal.simfail_run=false --workdir "$WORK/w_$1" >"$WORK/$1.log" 2>&1
  local rc=$?
  echo "$1: exit $rc"
  return $rc
}
fail() {
  cut -c1-600 "$WORK/$1.log" | tail -20
  echo "FAIL: $1: $2"
  exit 1
}
run same || fail same "an equivalent design was not proven"
grep -q "'boxtop' opened 1 box def(s).*: path" "$WORK/same.log" || fail same "the box that hides the readers was not opened"
grep -q "phase schedule refused" "$WORK/same.log" && fail same "the latch was refused"
run bad_latch
[ $? -eq 10 ] || fail bad_latch "a wrong latch input was not refuted"
run bad_path
[ $? -eq 10 ] || fail bad_path "a wrong datapath was not refuted"
echo "PASS: only the box that reads a gated-off latch is opened; mutants refute"
