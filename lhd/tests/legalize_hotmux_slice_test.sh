#!/usr/bin/env bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
set -euo pipefail
LHD="${LHD:-lhd/lhd}"
[ -x "$LHD" ] || LHD="./bazel-bin/lhd/lhd"
W=$(mktemp -d "${TEST_TMPDIR:-/tmp}/hotmuxslice.XXXXXX")
trap 'rm -rf "$W"' EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }

cat >"$W/hm.sv" <<'SV'
module addc(input logic [7:0] a, input logic [7:0] b, output logic [8:0] s);
  assign s = a + b;
endmodule

module hm(input logic [1:0] fmt, input logic [7:0] x0, input logic [7:0] x1, input logic [7:0] x2,
          output logic [2:0] q, output logic [1:0] p, output logic [8:0] s2);
  logic [8:0] s0, s1;
  logic [7:0] b1, b2;
  always_comb begin
    case (fmt)
      2'd0: q = {~s0[8], ~s1[8], ~s2[8]};
      2'd1: q = {s0[7], s1[7], s2[7]};
      2'd2: q = {s0[8], s1[8], s2[8]};
      default: q = {1'b1, x0[0], ~x0[0]};
    endcase
  end
  always_comb begin
    case ({q[1], fmt[0]})
      2'b00: p = {q[2], 1'b0};
      2'b01: p = {1'b1, q[2]};
      2'b10: p = {q[2], q[2]};
      default: p = 2'b01;
    endcase
  end
  assign b1 = q[2] ? ~x1 : x1;
  assign b2 = p[0] ? ~x2 : x2;
  addc c0(.a(x0), .b(x0), .s(s0));
  addc c1(.a(x1), .b(b1), .s(s1));
  addc c2(.a(x2), .b(b2), .s(s2));
endmodule

module hm0(input logic [1:0] fmt, input logic [7:0] x0, input logic [7:0] x1, input logic [7:0] x2,
           output logic [2:0] q, output logic [8:0] s2);
  logic [8:0] s0, s1;
  logic [7:0] b1, b2;
  always_comb begin
    case (fmt)
      2'd0: q = {~s0[8], ~s1[8], ~s2[8]};
      2'd1: q = {s0[7], s1[7], s2[7]};
      2'd2: q = {s0[8], s1[8], s2[8]};
      default: q = 3'b000;
    endcase
  end
  assign b1 = q[2] ? ~x1 : x1;
  assign b2 = q[1] ? ~x2 : x2;
  addc c0(.a(x0), .b(x0), .s(s0));
  addc c1(.a(x1), .b(b1), .s(s1));
  addc c2(.a(x2), .b(b2), .s(s2));
endmodule

module hm_true(input logic [1:0] fmt, input logic [7:0] x0, output logic [2:0] q);
  logic [8:0] s0;
  always_comb begin
    case (fmt)
      2'd0: q = {~s0[8], x0[1:0]};
      2'd1: q = {s0[7], x0[2:1]};
      default: q = 3'b000;
    endcase
  end
  addc c0(.a(x0), .b({7'd0, q[2]}), .s(s0));
endmodule
SV

"$LHD" compile "$W/hm.sv" --top hm --emit-dir "lg:$W/lg/" --workdir "$W/c" --emit diagnostics:"$W/c.jsonl" \
  >"$W/c.log" 2>&1 || { grep -o '"message":"[^"]*' "$W/c.log" | head -3; fail "hm: the false loop through a case was refused"; }
if grep -q '"code":"comb-loop"' "$W/c.jsonl"; then
  fail "hm: compiled, yet a comb-loop was reported"
fi
echo "ok: hm (a false loop through two case statements; the second selects on q[1]) compiles"

model() {
  cat >"$W/$1.prp" <<PRP
const dut_m = import("lg:hm")
test hm.$1 {
  mut t = dut_m
  tick 64 {
    const f = clock & 3
    const x0 = (clock * 37 + 11) & 0xff
    const x1 = (clock * 91 + 57) & 0xff
    const x2 = (clock * 53 + 7) & 0xff
    t.fmt = f
    t.x0 = x0
    t.x1 = x1
    t.x2 = x2
    step
    const s0 = x0 + x0
    mut q2 = 0
    if f == 0 { q2 = ((s0 >> 8) & 1) ^ 1 } elif f == 1 { q2 = $2 } elif f == 2 { q2 = (s0 >> 8) & 1 } else { q2 = 1 }
    mut b1 = x1
    if q2 == 1 { b1 = x1 ^ 0xff }
    const s1 = x1 + b1
    mut q1 = 0
    if f == 0 { q1 = ((s1 >> 8) & 1) ^ 1 } elif f == 1 { q1 = (s1 >> 7) & 1 } elif f == 2 { q1 = (s1 >> 8) & 1 } else { q1 = x0 & 1 }
    const sel = q1 * 2 + (f & 1)
    mut p = 1
    if sel == 0 { p = q2 * 2 } elif sel == 1 { p = 2 + q2 } elif sel == 2 { p = q2 * 3 }
    mut b2 = x2
    if (p & 1) == 1 { b2 = x2 ^ 0xff }
    const s2 = x2 + b2
    mut q0 = 0
    if f == 0 { q0 = ((s2 >> 8) & 1) ^ 1 } elif f == 1 { q0 = (s2 >> 7) & 1 } elif f == 2 { q0 = (s2 >> 8) & 1 } else { q0 = (x0 & 1) ^ 1 }
    assert(t.q == q2 * 4 + q1 * 2 + q0, "q")
    assert(t.p == p, "p")
    assert(t.s2 == s2, "s2")
  }
}
PRP
  "$LHD" sim "lg:$W/lg/" "$W/$1.prp" --workdir "$W/s_$1" --set sim.init_zero=true --set compile.unknown_zero=true \
    >"$W/s_$1.out" 2>&1
}
model good '(s0 >> 7) & 1' || { cat "$W/s_good.out"; fail "hm: lhd sim does not match the model"; }
grep -q '"status":"pass"' "$W/s_good.out" || { cat "$W/s_good.out"; fail "hm: lhd sim is not a pass"; }
echo "ok: hm matches the model on 64 vectors over every fmt value"
if model bad '(s0 >> 6) & 1' && grep -q '"status":"pass"' "$W/s_bad.out"; then
  fail "hm: a model with the fmt=1 arm changed also passed -- the comparison cannot see the arms"
fi
echo "ok: a model with one arm changed fails (the comparison discriminates)"

"$LHD" compile "$W/hm.sv" --top hm0 --emit-dir "lg:$W/lg0/" --workdir "$W/c0" --emit diagnostics:"$W/c0.jsonl" \
  >"$W/c0.log" 2>&1 || { grep -o '"message":"[^"]*' "$W/c0.log" | head -3; fail "hm0: the false loop through a case was refused"; }
if grep -q '"code":"comb-loop"' "$W/c0.jsonl"; then
  fail "hm0: compiled, yet a comb-loop was reported"
fi
cat >"$W/m0.prp" <<'PRP'
const dut_m = import("lg:hm0")
test hm0.good {
  mut t = dut_m
  tick 64 {
    const f = clock & 3
    const x0 = (clock * 37 + 11) & 0xff
    const x1 = (clock * 91 + 57) & 0xff
    const x2 = (clock * 53 + 7) & 0xff
    t.fmt = f
    t.x0 = x0
    t.x1 = x1
    t.x2 = x2
    step
    const s0 = x0 + x0
    mut q2 = 0
    if f == 0 { q2 = ((s0 >> 8) & 1) ^ 1 } elif f == 1 { q2 = (s0 >> 7) & 1 } elif f == 2 { q2 = (s0 >> 8) & 1 }
    mut b1 = x1
    if q2 == 1 { b1 = x1 ^ 0xff }
    const s1 = x1 + b1
    mut q1 = 0
    if f == 0 { q1 = ((s1 >> 8) & 1) ^ 1 } elif f == 1 { q1 = (s1 >> 7) & 1 } elif f == 2 { q1 = (s1 >> 8) & 1 }
    mut b2 = x2
    if q1 == 1 { b2 = x2 ^ 0xff }
    const s2 = x2 + b2
    mut q0 = 0
    if f == 0 { q0 = ((s2 >> 8) & 1) ^ 1 } elif f == 1 { q0 = (s2 >> 7) & 1 } elif f == 2 { q0 = (s2 >> 8) & 1 }
    assert(t.q == q2 * 4 + q1 * 2 + q0, "q")
    assert(t.s2 == s2, "s2")
  }
}
PRP
"$LHD" sim "lg:$W/lg0/" "$W/m0.prp" --workdir "$W/s_m0" --set sim.init_zero=true --set compile.unknown_zero=true \
  >"$W/s_m0.out" 2>&1 || { cat "$W/s_m0.out"; fail "hm0: lhd sim does not match the model"; }
grep -q '"status":"pass"' "$W/s_m0.out" || { cat "$W/s_m0.out"; fail "hm0: lhd sim is not a pass"; }
echo "ok: hm0 (one case, zero default, its slices read directly) compiles and matches the model on 64 vectors"

if "$LHD" compile "$W/hm.sv" --top hm_true --emit-dir "lg:$W/lg_true/" --workdir "$W/c_true" \
  --emit diagnostics:"$W/c_true.jsonl" >"$W/c_true.log" 2>&1; then
  fail "hm_true: a true combinational loop through a case was not refused"
fi
grep -q '"code":"comb-loop"' "$W/c_true.jsonl" || { grep -o '"message":"[^"]*' "$W/c_true.log" | head -3; fail "hm_true: expected comb-loop"; }
echo "ok: hm_true (a true loop) is still refused as comb-loop"
echo "PASS: legalize_hotmux_slice_test"
