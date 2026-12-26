#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# The Pyrope testbench of a refuted pair (formal.simfail): it is written with the caller's compile.* settings, it
# compiles when a port has an escaped name, and a side that cannot be written is reported without -d.
set -euo pipefail
LHD="${LHD:-./bazel-bin/lhd/lhd}"
if [ ! -x "$LHD" ]; then LHD=./lhd/lhd; fi
LHD="$(cd "$(dirname "$LHD")" && pwd)/$(basename "$LHD")"
WORK="${TEST_TMPDIR:-$(mktemp -d)}"
cd "$WORK"
fail() { echo "FAIL: $*"; exit 1; }

# refute TAG EFFORT [--set ...]: TAG.r.v against TAG.i.v, which must differ.
refute() {
  local tag=$1 effort=$2 code=0
  shift 2
  "$LHD" lec --ref "$tag.r.v" --impl "$tag.i.v" --top top --set formal.effort="$effort" --set formal.simfail_run=false "$@" \
    --workdir "$tag.$effort" > "$tag.$effort.log" 2>&1 || code=$?
  [ "$code" = 10 ] || fail "$tag ($effort): exit $code, expected a refute"
}
replayable() {
  [ -s "$1/simfail_top.prp" ] || fail "$1: no testbench"
  "$LHD" compile "$1/simfail_top.prp" --top __simfail_dut_pair --workdir "$1/again" > "$1/again.log" 2>&1 || fail "$1: the testbench does not compile"
}

# The mask of this inout exists only under the setting.
PAD='module top(input clk, input e, input [1:0] a, inout [1:0] p, output [1:0] y); reg [1:0] r; always @(posedge clk) r <= a; assign p = e ? r : 2'"'"'bz;'
echo "$PAD assign y = p; endmodule" > pad.r.v
echo "$PAD assign y = ~p; endmodule" > pad.i.v
HEAD='module top(input clk, input [1:0] a, input [1:0] \i-n , output [1:0] \r-s , output \t.u ); reg [1:0] r; assign \r-s = r; assign \t.u = a[0];'
echo "$HEAD always @(posedge clk) r <= a & \\i-n ; endmodule" > name.r.v
echo "$HEAD always @(posedge clk) r <= a | \\i-n ; endmodule" > name.i.v
for effort in proof test; do
  refute pad $effort --set compile.slang.inout_pair=true
  replayable pad.$effort
  refute name $effort
  replayable name.$effort
  grep -qF '`impl_r-s`' name.$effort/simfail_top.prp || fail "the prefix is outside of the escaped name"
done

# A cell known only through --lib does not compile as Pyrope source.
echo 'module cel(input a, input b, output y); assign y = a ^ b; endmodule' > cel.v
"$LHD" compile cel.v --top cel --emit-dir lg:cells --workdir cel.w > cel.log 2>&1 || fail "cell library"
echo 'module top(input a, input b, output y); assign y = a & b; endmodule' > cell.r.v
echo 'module top(input a, input b, output y); cel u(.a(a), .b(b), .y(y)); endmodule' > cell.i.v
refute cell test --lib lg:cells
grep -q '"severity":"note","code":"simfail-skip"' cell.test.log || fail "no testbench and no reason"
echo "lec_witness_test: PASSED"
