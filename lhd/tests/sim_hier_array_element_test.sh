#!/usr/bin/env bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
set -euo pipefail
LHD="${LHD:-lhd/lhd}"
[ -x "$LHD" ] || LHD="./bazel-bin/lhd/lhd"
W=$(mktemp -d "${TEST_TMPDIR:-/tmp}/hierelem.XXXXXX")
trap 'rm -rf "$W"' EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }

cat >"$W/hier.sv" <<'SV'
module regs(input logic clk, input logic [7:0] d, output logic [7:0] q0);
  logic [15:0]       cnt;
  logic [15:0]       arr [4];
  logic [7:0]        mem [0:3];
  logic signed [7:0] sarr [2];
  always_ff @(posedge clk) begin
    cnt <= cnt + 16'd1;
    mem[cnt[1:0]] <= d;
  end
  assign arr[0]  = cnt;
  assign arr[1]  = {d, d};
  assign arr[2]  = cnt ^ 16'h5a5a;
  assign arr[3]  = '0;
  assign sarr[0] = -8'sd3;
  assign sarr[1] = 8'sd5;
  assign q0      = arr[0][7:0];
endmodule

module mid(input logic clk, input logic [7:0] d);
  regs r(.clk, .d, .q0());
endmodule

module top(input logic clk, input logic [7:0] d, output logic [15:0] e0, output logic [15:0] e1,
           output logic [7:0] hi2, output logic [15:0] deep0, output logic [7:0] m2, output logic [7:0] own2,
           output logic [15:0] s0);
  logic [15:0] pcnt;
  logic [7:0]  pm [0:3];
  always_ff @(posedge clk) begin
    pcnt <= pcnt + 16'd1;
    pm[pcnt[1:0]] <= d;
  end
  regs c(.clk, .d, .q0());
  mid  m(.clk, .d);
  assign e0    = c.arr[0];
  assign e1    = c.arr[1];
  assign hi2   = c.arr[2][15:8];
  assign deep0 = m.r.arr[0];
  assign m2    = c.mem[2];
  assign own2  = pm[2];
  assign s0    = c.sarr[0];
endmodule

module top_dyn(input logic clk, input logic [7:0] d, input logic [1:0] i, output logic [15:0] y);
  regs c(.clk, .d, .q0());
  assign y = c.arr[i];
endmodule
SV

"$LHD" compile "$W/hier.sv" --top top --emit-dir "lg:$W/lg/" --workdir "$W/c" --emit diagnostics:"$W/c.jsonl" \
  >"$W/c.log" 2>&1 || { cat "$W/c.log"; fail "constant elements of a child's arrays: compile"; }
cat >"$W/tb.prp" <<'PRP'
const dut_m = import("lg:top")
test top.elements {
  mut t = dut_m
  tick 8 {
    t.d = clock * 7 + 1
    step
    assert(t.e0 == clock + 1, "c.arr[0] is the child's counter")
    assert(t.deep0 == t.e0, "m.r.arr[0] is passed up two levels")
    assert(t.e1 == (clock * 7 + 1) * 257, "c.arr[1] follows the child's input")
    assert(t.hi2 == (((t.e0 ^ 0x5a5a) >> 8) & 0xff), "a part-select of c.arr[2]")
    assert(t.m2 == t.own2, "c.mem[2] is the child's memory entry")
    assert(t.s0 == 0xfffd, "a signed element is sign-extended by its use")
  }
}
PRP
"$LHD" sim "lg:$W/lg/" "$W/tb.prp" --workdir "$W/s" --set sim.init_zero=true --set compile.unknown_zero=true \
  >"$W/s.out" 2>&1 || { cat "$W/s.out"; fail "constant elements of a child's arrays: sim"; }
grep -q '"status":"pass"' "$W/s.out" || { cat "$W/s.out"; fail "constant elements of a child's arrays: not a pass"; }
echo "ok constant elements of a child's arrays"

if "$LHD" compile "$W/hier.sv" --top top_dyn --emit-dir "lg:$W/lg_dyn/" --workdir "$W/c_dyn" \
  --emit diagnostics:"$W/c_dyn.jsonl" >"$W/c_dyn.log" 2>&1; then
  fail "a runtime index into a child's array was not refused"
fi
grep -q 'unsupported-hierarchical-reference' "$W/c_dyn.jsonl" \
  || { cat "$W/c_dyn.log"; fail "a runtime index into a child's array: expected a refusal by name"; }
echo "ok a runtime index into a child's array refused"
echo "PASS sim_hier_array_element"
