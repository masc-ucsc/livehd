#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# One process that resets several registers asynchronously, through both yosys readers. yosys-slang aborted on it in a
# GCC 14 build: packages/sv_elab.patch looped over the chunks of a temporary. `held` is written only by the reset, so it
# keeps that value. Each netlist is proven equivalent to the source, and a wrong reset value is refuted.
set -u
W="${TEST_TMPDIR:-/tmp/yosys_async_reset_$$}"
mkdir -p "$W"
LHD="${LHD:-$PWD/lhd/lhd}"
[[ -x "$LHD" ]] || LHD="$PWD/bazel-bin/lhd/lhd"
fail() { echo "FAIL: $*" >&2; exit 1; }

cat >"$W/areset.v" <<'V'
module areset(input clk, rst_n, input [3:0] d, output reg [3:0] first, second, output reg [1:0] held);
  always @(posedge clk or negedge rst_n)
    if (!rst_n) begin
      first <= 4'd3;
      second <= 4'd0;
      held <= 2'd2;
    end else begin
      first <= d;
      second <= first;
    end
endmodule
V
sed "s/first <= 4'd3/first <= 4'd5/" "$W/areset.v" >"$W/wrong.v"

verdict() { # ref impl workdir
  "$LHD" lec --ref "$1" --impl "$2" --top areset --workdir "$3" --set formal.effort=proof 2>/dev/null | grep -o '"verdict":"[^"]*"' | head -1
}
for reader in yosys-slang yosys-verilog; do
  "$LHD" compile "$W/areset.v" --reader "$reader" --top areset --workdir "$W/w_$reader" --emit-dir "lg:$W/lg_$reader" >"$W/$reader.log" 2>&1 \
    || { tail -20 "$W/$reader.log" >&2; fail "$reader: compile failed"; }
  v=$(verdict "verilog:$W/areset.v" "lg:$W/lg_$reader" "$W/lec_$reader")
  [[ "$v" == *proven-full* || "$v" == *proven-bounded* ]] || fail "$reader: not proven equivalent to the source ($v)"
  v=$(verdict "verilog:$W/wrong.v" "lg:$W/lg_$reader" "$W/lecw_$reader")
  [[ "$v" == *refuted* ]] || fail "$reader: a wrong reset value was not refuted ($v)"
done
echo "PASS: several registers with one asynchronous reset, through both yosys readers"
