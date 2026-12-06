#!/usr/bin/env bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
set -euo pipefail
LHD="${LHD:-lhd/lhd}"
[ -x "$LHD" ] || LHD="./bazel-bin/lhd/lhd"
W=$(mktemp -d "${TEST_TMPDIR:-/tmp}/lanebypass.XXXXXX")
trap 'rm -rf "$W"' EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }

cat >"$W/sel.sv" <<'SV'
module top(input logic [5:0] valid, input logic [26:0] p0, p1, p2, p3, p4, p5, input logic [2:0] sel,
           input logic [12:0] lo, output logic [40:0] tgt);
  wire [26:0] g0 = valid[0] ? p0 : 27'h0;
  wire [26:0] g1 = valid[1] ? p1 : 27'h0;
  wire [26:0] g2 = valid[2] ? p2 : 27'h0;
  wire [26:0] g3 = valid[3] ? p3 : 27'h0;
  wire [26:0] g4 = valid[4] ? p4 : 27'h0;
  wire [26:0] g5 = valid[5] ? p5 : 27'h0;
  wire [26:0] c1 = sel == 3'h1 ? g1 : g0;
  wire [26:0] c2 = sel == 3'h2 ? g2 : c1;
  wire [26:0] c3 = sel == 3'h3 ? g3 : c2;
  wire [26:0] c4 = sel == 3'h4 ? g4 : c3;
  wire [26:0] c5 = sel == 3'h5 ? g5 : c4;
  wire [26:0] c6 = sel == 3'h6 ? g4 : c5;
  wire [26:0] c7 = sel == 3'h7 ? g5 : c6;
  assign tgt = {c7, lo, 1'h0};
endmodule
SV

"$LHD" compile "$W/sel.sv" --top top --emit-dir "lg:$W/lg/" --workdir "$W/c" --emit diagnostics:"$W/c.jsonl" \
  >"$W/c.log" 2>&1 || { cat "$W/c.log"; cat "$W/c.jsonl" 2>/dev/null || true; fail "lane through a bypassed assignment: compile"; }
echo "ok lane through a bypassed assignment: compile"

cat >"$W/tb.prp" <<'PRP'
const dut_m = import("lg:top")
test top.lanes {
  mut t = dut_m
  tick 64 {
    const vv = (clock * 37 + 11) & 63
    const ss = (clock * 5 + 2) & 7
    const ll = (clock * 1237 + 77) & 8191
    const q0 = (clock * 39088169 + 67108865) & 134217727
    const q1 = (clock * 63245986 + 100000007) & 134217727
    const q2 = (clock * 24157817 + 134217727) & 134217727
    const q3 = (clock * 14930352 + 75025) & 134217727
    const q4 = (clock * 9227465 + 117440512) & 134217727
    const q5 = (clock * 5702887 + 3524578) & 134217727
    t.valid = vv
    t.sel = ss
    t.lo = ll
    t.p0 = q0
    t.p1 = q1
    t.p2 = q2
    t.p3 = q3
    t.p4 = q4
    t.p5 = q5
    mut h0:U27 = 0
    mut h1:U27 = 0
    mut h2:U27 = 0
    mut h3:U27 = 0
    mut h4:U27 = 0
    mut h5:U27 = 0
    if (vv & 1) != 0 { h0 = q0 }
    if (vv & 2) != 0 { h1 = q1 }
    if (vv & 4) != 0 { h2 = q2 }
    if (vv & 8) != 0 { h3 = q3 }
    if (vv & 16) != 0 { h4 = q4 }
    if (vv & 32) != 0 { h5 = q5 }
    mut pick:U27 = h0
    if ss == 1 { pick = h1 }
    if ss == 2 { pick = h2 }
    if ss == 3 { pick = h3 }
    if ss == 4 or ss == 6 { pick = h4 }
    if ss == 5 or ss == 7 { pick = h5 }
    const want = (pick << 14) | (ll << 1)
    step
    assert(t.tgt == want, "lane through a bypassed assignment")
  }
}
PRP
"$LHD" sim "lg:$W/lg/" "$W/tb.prp" --workdir "$W/s" --set sim.init_zero=true --set compile.unknown_zero=true \
  >"$W/s.out" 2>&1 || { cat "$W/s.out"; fail "lane through a bypassed assignment: sim"; }
grep -q '"status":"pass"' "$W/s.out" || { cat "$W/s.out"; fail "lane through a bypassed assignment: not a pass"; }
echo "ok lane through a bypassed assignment: values"
echo "PASS compile_concat_lane_bypass"
