#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
# Two nested clock gates mapped into one `clk & L1 & L2` cell. L2's window is
# `!(clk & L1)`, open while the outer gate is off, and its reader has no net of
# the outer gate: it has the terms of that gate. A reader that lacks one of them
# sees L2 while the outer gate is off and must never pass.
set -euo pipefail
LHD=./bazel-bin/lhd/lhd
if [ ! -x "$LHD" ]; then LHD=./lhd/lhd; fi
test -x "$LHD"
LHD=$(realpath "$LHD")
WORK="${TEST_TMPDIR:-$(mktemp -d /tmp/lec_folded_gate.XXXXXX)}"
mkdir -p "$WORK"
model() {  # NAME CLOCK
  cat >"$WORK/$1.v" <<SV
module nest(input clk, a, b, input [3:0] d, output reg [3:0] q);
  reg l1, l2;
  wire g1 = clk & l1;
  always_latch if (!clk) l1 = a;
  always_latch if (!g1) l2 = b;
  wire g2 = $2;
  always @(posedge g2) q <= d;
endmodule
SV
}
model nested "g1 & l2"
model folded "clk & l1 & l2"
model chained "(clk & l2) & l1"
model no_outer "clk & l2"
model no_inner "clk & l1"
model either "clk & (l1 | l2)"
check() {  # NAME pass|fail [REF]
  local rc=0
  "$LHD" lec --impl "verilog:$WORK/$1.v" --ref "verilog:$WORK/${3:-nested}.v" --top nest --workdir "$WORK/work_$1" \
    --set formal.effort=proof --set formal.semdiff=off --set formal.work_budget=15 >"$WORK/$1.log" 2>&1 || rc=$?
  if [ "$2" = pass ] && { [ "$rc" != 0 ] || ! grep -q "^lec: 'nest' PROVEN" "$WORK/$1.log"; }; then
    cat "$WORK/$1.log" >&2
    echo "FAIL: $1 (exit $rc) was not proven" >&2
    exit 1
  fi
  if [ "$2" = fail ] && [ "$rc" != 7 ] && [ "$rc" != 10 ]; then
    cat "$WORK/$1.log" >&2
    echo "FAIL: $1 (exit $rc) drops a gate term and was accepted" >&2
    exit 1
  fi
  echo "$1: exit $rc"
}
check folded pass
check chained pass
check no_outer fail
check no_inner fail
check either fail

# A write-commit latch with a level reset on the gated clock (minion's CSRs).
# Its enable latch closes together with the gate's own, so the gate has to be
# read as it closes. A mapper with an AO21 cell writes the window `rst | gate`.
commit() {  # NAME ENABLE LATCH
  cat >"$WORK/$1.v" <<SV
module nest(input clk, a, b, rst, d, output reg q);
  reg l1, en, w;
  wire g1 = clk & l1;
  always_latch if (!clk) l1 = a;
  always_latch if (!g1) en = $2;
  always_latch $3
  always @(negedge clk) q <= w;
endmodule
SV
}
commit commit b "if (rst) w = 1'b0; else if (g1 & en) w = d;"
commit ao21 b "if ((clk & l1 & en) | rst) w = d & ~rst;"
commit nand b "if (~(~(g1 & en) & ~rst)) w = d & ~rst;"
commit same_edge "b & a" "if ((g1 & en) | rst) w = d & ~rst;"
commit wrong_reset b "if ((g1 & en) | rst) w = d | rst;"
commit wrong_enable "~b" "if ((g1 & en) | rst) w = d & ~rst;"
commit no_gate b "if ((clk & en) | rst) w = d & ~rst;"
check ao21 pass commit
check nand pass commit
check same_edge pass commit
check wrong_reset fail commit
check wrong_enable fail commit
check no_gate fail commit
echo 'PASS: folded nested gates and gated level-reset latches prove; mutants do not'
