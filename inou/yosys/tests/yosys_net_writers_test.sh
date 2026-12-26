#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# lhd_net_writers (inou/yosys/yosys_net_writers.cpp): both yosys readers refuse a net with several writers, and a cell
# that can release its net, instead of keeping one writer or none. One writer per bit still compiles, and so do the
# writers of a net that nothing reads.
set -u
W="${TEST_TMPDIR:-/tmp/yosys_net_writers_$$}"
mkdir -p "$W"
LHD="${LHD:-$PWD/lhd/lhd}"
[[ -x "$LHD" ]] || LHD="$PWD/bazel-bin/lhd/lhd"
fail() { echo "FAIL: $*" >&2; exit 1; }

cat >"$W/tristate.v" <<'V'
module tristate(input a, b, ea, eb, output q);
  assign q = ea ? a : 1'bz;
  assign q = eb ? b : 1'bz;
endmodule
V
cat >"$W/children.v" <<'V'
module inv(input a, output o);
  assign o = ~a;
endmodule
module children(input a, b, output q);
  inv x(a, q);
  inv y(b, q);
endmodule
V
cat >"$W/direct.v" <<'V'
module direct(input a, b, output q);
  assign q = a;
  assign q = b;
endmodule
V
cat >"$W/constant.v" <<'V'
module constant(input a, b, output q);
  assign q = a & b;
  assign q = 1'b0;
endmodule
V
cat >"$W/slices.v" <<'V'
module slices(input [3:0] a, input b, output [3:0] q, output r);
  assign q[1:0] = a[1:0];
  assign q[3:2] = {a[3], b};
  assign r = b;
endmodule
V

# The integer of two loops has one writer per process, and nothing reads it.
cat >"$W/loops.v" <<'V'
module loops(input clk, input [3:0] a, b, output reg [3:0] q, output reg [3:0] r);
  integer i;
  always @(posedge clk) for (i = 0; i < 4; i = i + 1) q[i] <= a[3-i];
  always @* for (i = 0; i < 4; i = i + 1) r[i] = b[3-i];
endmodule
V
# A z constant that reaches an output through multiplexers.
cat >"$W/muxed.v" <<'V'
module muxed(input a, b, ea, eb, output q);
  assign q = ea ? a : eb ? b : 1'bz;
endmodule
V

for reader in yosys-slang yosys-verilog; do
  for top in tristate children direct constant muxed; do
    [[ "$reader $top" == "yosys-slang muxed" ]] && continue  # its front end reads this z as x, with a warning
    if "$LHD" compile "$W/$top.v" --reader "$reader" --top "$top" --workdir "$W/w_${top}_$reader" >"$W/log" 2>&1; then
      fail "$top.v ($reader): a lost writer was not reported"
    fi
    grep -rhE "Module .*$top: the (net|output port) .*q.* (has several writers|can release)" "$W/log" "$W/w_${top}_$reader/logs" >/dev/null \
      || { tail -20 "$W/log" >&2; fail "$top.v ($reader): refused without the reason"; }
  done
  for top in slices loops; do
    "$LHD" compile "$W/$top.v" --reader "$reader" --top "$top" --workdir "$W/w_${top}_$reader" --emit "verilog:$W/${top}_$reader.v" >"$W/log" 2>&1 \
      || { tail -20 "$W/log" >&2; fail "$top.v ($reader): nets with one writer that matters were refused"; }
  done
done
echo "PASS: the yosys readers refuse a net that would lose a writer"
