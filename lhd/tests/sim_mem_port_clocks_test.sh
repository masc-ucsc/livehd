#!/usr/bin/env bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
set -euo pipefail
LHD="${LHD:-lhd/lhd}"
[ -x "$LHD" ] || LHD="./bazel-bin/lhd/lhd"
W=$(mktemp -d "${TEST_TMPDIR:-/tmp}/memclk.XXXXXX")
trap 'rm -rf "$W"' EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }

cat >"$W/dpram.v" <<'SV'
module dpram(input clk_a, input clk_b, input we_a, input we_b, input [1:0] addr_a, input [1:0] addr_b,
             input [7:0] din_a, input [7:0] din_b, output reg [7:0] q_a, output reg [7:0] q_b);
  reg [7:0] mem [0:3];
  always @(posedge clk_a) begin
    if (we_a) mem[addr_a] <= din_a;
    q_a <= mem[addr_a];
  end
  always @(posedge clk_b) begin
    if (we_b) mem[addr_b] <= din_b;
    q_b <= mem[addr_b];
  end
endmodule

module dp_same(input clk, input we_a, input we_b, input [1:0] addr_a, input [1:0] addr_b,
               input [7:0] din_a, input [7:0] din_b, output [7:0] q_a, output [7:0] q_b);
  dpram u(.clk_a(clk), .clk_b(clk), .we_a(we_a), .we_b(we_b), .addr_a(addr_a), .addr_b(addr_b),
          .din_a(din_a), .din_b(din_b), .q_a(q_a), .q_b(q_b));
endmodule

module dp_gated(input clk, input en_b, input we_a, input we_b, input [1:0] addr_a, input [1:0] addr_b,
                input [7:0] din_a, input [7:0] din_b, output [7:0] q_a, output [7:0] q_b);
  reg l;
  always_latch if (!clk) l = en_b;
  wire clk_b = l & clk;
  dpram u(.clk_a(clk), .clk_b(clk_b), .we_a(we_a), .we_b(we_b), .addr_a(addr_a), .addr_b(addr_b),
          .din_a(din_a), .din_b(din_b), .q_a(q_a), .q_b(q_b));
endmodule

module dp_inv(input clk, input we_a, input we_b, input [1:0] addr_a, input [1:0] addr_b,
              input [7:0] din_a, input [7:0] din_b, output [7:0] q_a, output [7:0] q_b);
  dpram u(.clk_a(clk), .clk_b(~clk), .we_a(we_a), .we_b(we_b), .addr_a(addr_a), .addr_b(addr_b),
          .din_a(din_a), .din_b(din_b), .q_a(q_a), .q_b(q_b));
endmodule

module mixed_edge(input clk, input we, input [1:0] wa, input [7:0] d, input [1:0] ra, output [7:0] q);
  reg [7:0] mem [0:3];
  always @(posedge clk) if (we) mem[wa] <= d;
  always @(negedge clk) if (we) mem[wa + 2'd1] <= d;
  assign q = mem[ra];
endmodule
SV

compile() {
  "$LHD" compile "$W/dpram.v" --top "$1" --emit-dir "lg:$W/lg_$1/" --workdir "$W/c_$1" >"$W/c_$1.log" 2>&1 \
    || { cat "$W/c_$1.log"; fail "compile $1"; }
}
sim() {
  local rc=0
  "$LHD" sim "lg:$W/lg_$1/" "$2" --workdir "$W/s_$1" --set sim.init_zero=true --set compile.unknown_zero=true \
    >"$W/s_$1.out" 2>&1 || rc=$?
  return "$rc"
}

compile dp_same
cat >"$W/same_tb.prp" <<'PRP'
const dut_m = import("lg:dp_same")
test dp_same.cross {
  mut d = dut_m
  tick 4 {
    d.we_a   = clock == 0
    d.we_b   = clock == 0
    d.addr_a = if clock == 0 { 0 } else { 1 }
    d.addr_b = if clock == 0 { 1 } else { 0 }
    d.din_a  = 0x11
    d.din_b  = 0x22
    step
    if clock >= 1 {
      assert(d.q_a == 0x22, "port a reads what port b wrote")
      assert(d.q_b == 0x11, "port b reads what port a wrote")
    }
  }
}
PRP
sim dp_same "$W/same_tb.prp" || { cat "$W/s_dp_same.out"; fail "ports on two clock inputs tied to one clock: sim"; }
grep -q '"status":"pass"' "$W/s_dp_same.out" || { cat "$W/s_dp_same.out"; fail "ports on two clock inputs tied to one clock: not a pass"; }
echo "ok ports on two clock inputs tied to one clock"

compile dp_gated
cat >"$W/gated_tb.prp" <<'PRP'
const dut_m = import("lg:dp_gated")
test dp_gated.gate {
  mut d = dut_m
  tick 4 {
    d.en_b   = clock == 1 or clock == 2
    d.we_a   = clock == 0
    d.we_b   = clock <= 1
    d.addr_a = if clock == 0 { 0 } elif clock == 1 { 1 } elif clock == 2 { 2 } else { 0 }
    d.addr_b = if clock == 0 { 1 } elif clock == 1 { 2 } elif clock == 2 { 0 } else { 2 }
    d.din_a  = 0x11
    d.din_b  = if clock == 0 { 0x22 } else { 0x33 }
    step
    if clock == 1 {
      assert(d.q_a == 0, "port b's write behind its closed gate did not land")
    } elif clock == 2 {
      assert(d.q_a == 0x33, "port b's write through its open gate landed")
      assert(d.q_b == 0x11, "port a's write landed while port b's gate was closed")
    } elif clock == 3 {
      assert(d.q_a == 0x11, "port a reads on its own clock")
      assert(d.q_b == 0x11, "port b's read register holds while its gate is closed")
    }
  }
}
PRP
sim dp_gated "$W/gated_tb.prp" || { cat "$W/s_dp_gated.out"; fail "port b behind a clock gate: sim"; }
grep -q '"status":"pass"' "$W/s_dp_gated.out" || { cat "$W/s_dp_gated.out"; fail "port b behind a clock gate: not a pass"; }
echo "ok port b behind a clock gate"

compile dp_inv
sed 's/dp_same/dp_inv/g' "$W/same_tb.prp" >"$W/inv_tb.prp"
if sim dp_inv "$W/inv_tb.prp"; then
  fail "a memory written at both clock edges was simulated"
fi
grep -q "has write ports on opposite clock edges" "$W/s_dp_inv.out" \
  || { cat "$W/s_dp_inv.out"; fail "port b on the inverted clock: expected a refusal by name"; }
echo "ok port b on the inverted clock refused"

compile mixed_edge
cat >"$W/mixed_tb.prp" <<'PRP'
const dut_m = import("lg:mixed_edge")
test mixed_edge.run {
  mut d = dut_m
  tick 2 {
    d.we = true
    d.wa = 0
    d.d  = 0x11
    d.ra = 0
    step
  }
}
PRP
if sim mixed_edge "$W/mixed_tb.prp"; then
  fail "a memory port on the other edge of its module's clock was simulated"
fi
grep -q "memory ports on different clocks" "$W/s_mixed_edge.out" \
  || { cat "$W/s_mixed_edge.out"; fail "a port on the other edge inside one module: expected a refusal by name"; }
echo "ok a port on the other edge inside one module refused"
echo "PASS sim_mem_port_clocks"
