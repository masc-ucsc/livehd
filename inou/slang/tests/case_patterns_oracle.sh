#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# Reader oracle for the bit-pattern matches of case / casez / casex /
# `case ... inside` / `inside` / `==?` / `!=?`. LEC of the Verilog against the
# Pyrope regenerated from it cannot see a reader bug (both sides come through
# the reader), so this test checks KNOWN outputs with `lhd sim`:
#   - `case (s) inside` items with wildcard digits (they read as 0 before);
#   - a plain `case` item with x or z digits never matches a two-state selector;
#   - wildcard patterns wider than 64 bits, in every form;
#   - a range item over a signed selector compares signed;
#   - the one-hot idiom `case (1'b1) (s ==? 4'b1???): ...` is accepted;
#   - a constant selector with x/z digits is decided by the kind of the case.
# Forms with no two-state meaning are errors, never a silent guess.

set -u
LHD=${LHD:-lhd/lhd}
W="${TEST_TMPDIR:-/tmp/slang_case_patterns_oracle_$$}"
mkdir -p "$W"

cat >"$W/oracle.sv" <<'V'
module patterns(input [3:0] s, input signed [2:0] t, input [79:0] w,
                output logic [1:0] ci, output in1, output eq, output ne, output logic [1:0] sr,
                output logic px, output logic [1:0] oh, output logic [1:0] wc, output wi, output we,
                output logic [1:0] cx, output logic [1:0] kz, output logic [1:0] kc);
  localparam logic [3:0] PAT = 4'b1?0?;
  always_comb case (s) inside
    4'b1??1: ci = 2'd1;
    4'b01??: ci = 2'd2;
    default: ci = 2'd3;
  endcase
  assign in1 = s inside {4'b?11?, 4'd1};
  assign eq  = s ==? PAT;
  assign ne  = s !=? 4'b0xx1;
  always_comb case (t) inside
    [-3'sd2 : 3'sd1]: sr = 2'd1;
    default:          sr = 2'd2;
  endcase
  always_comb case (s)
    4'b1x0z: px = 1'b1;
    default: px = 1'b0;
  endcase
  always_comb case (1'b1)
    (s ==? 4'b1???): oh = 2'd1;
    (s ==? 4'b01??): oh = 2'd2;
    default:         oh = 2'd3;
  endcase
  always_comb case (w) inside
    {8'hA?, 64'b?, 8'h5?}: wc = 2'd1;
    {8'hB0, 72'b?}:        wc = 2'd2;
    default:               wc = 2'd3;
  endcase
  assign wi = w inside {{76'b?, 4'hF}};
  assign we = w ==? {4'hA, 76'b?};
  always_comb casex (s)
    4'b1x0z: cx = 2'd1;
    4'bx1xx: cx = 2'd2;
    default: cx = 2'd3;
  endcase
  always_comb casez (2'b1z)
    2'b0?:   kz = 2'd1;
    2'b10:   kz = 2'd2;
    default: kz = 2'd3;
  endcase
  always_comb case (2'b1z)
    2'b10:   kc = 2'd1;
    2'b1z:   kc = 2'd2;
    default: kc = 2'd3;
  endcase
endmodule
module oracle_top(input [3:0] s, input [2:0] t, input [79:0] w,
                  output [1:0] ci, output in1, output eq, output ne, output [1:0] sr, output px, output [1:0] oh,
                  output [1:0] wc, output wi, output we, output [1:0] cx, output [1:0] kz, output [1:0] kc);
  patterns p(.t(t), .*);
endmodule
V

"$LHD" compile verilog --top oracle_top --emit-dir "lg:$W/lg" --workdir "$W/cl" -q -- "$W/oracle.sv" >"$W/cl.log" 2>&1 \
  || { echo "FAIL: reading the Verilog failed" >&2; cat "$W/cl.log" >&2; exit 1; }

cat >"$W/oracle.prp" <<'PRP'
const top = import("lg:oracle_top")
test oracle.known_outputs {
  mut d = top
  tick 128 {
    const s:U4 = clock & 15
    const n:U3 = (clock >> 4) & 7
    const k:U2 = clock & 3
    d.s = s
    d.t = n
    d.w = if k == 0 { 0xA0000000000000000050 } elif k == 1 { 0xB000000000000000000F } elif k == 2 { 0xAF123456789ABCDEF05F } else { 0xA0000000000000000060 }
    step
    const b0 = s & 1
    const b1 = (s >> 1) & 1
    const b2 = (s >> 2) & 1
    const b3 = (s >> 3) & 1
    assert(d.ci == (if b3 == 1 and b0 == 1 { 1 } elif b3 == 0 and b2 == 1 { 2 } else { 3 }), "case inside")
    assert(d.in1 == (if (b2 == 1 and b1 == 1) or s == 1 { 1 } else { 0 }), "inside")
    assert(d.eq == (if b3 == 1 and b1 == 0 { 1 } else { 0 }), "wildcard equality through a parameter")
    assert(d.ne == (if b3 == 0 and b0 == 1 { 0 } else { 1 }), "wildcard inequality")
    assert(d.sr == (if n >= 6 or n <= 1 { 1 } else { 2 }), "signed range item")
    assert(d.px == 0, "x item never matches")
    assert(d.oh == (if b3 == 1 { 1 } elif b2 == 1 { 2 } else { 3 }), "one-hot wildcard arms")
    assert(d.wc == (if k == 0 or k == 2 { 1 } elif k == 1 { 2 } else { 3 }), "wide case inside")
    assert(d.wi == (if k == 1 or k == 2 { 1 } else { 0 }), "wide inside")
    assert(d.we == (if k == 1 { 0 } else { 1 }), "wide wildcard equality")
    assert(d.cx == (if b3 == 1 and b1 == 0 { 1 } elif b2 == 1 { 2 } else { 3 }), "casex")
    assert(d.kz == 2, "casez of a constant with a z digit")
    assert(d.kc == 2, "case of a constant with a z digit")
  }
}
PRP
"$LHD" sim "lg:$W/lg" "$W/oracle.prp" --workdir "$W/sim" -q >"$W/sim.log" 2>&1 \
  || { echo "FAIL: lhd sim oracle failed" >&2; cat "$W/sim.log" >&2; exit 1; }

expect_error() {  # name code verilog
  printf '%s\n' "$3" >"$W/$1.sv"
  if "$LHD" compile verilog --emit-dir "pyrope:$W/$1_prp" --workdir "$W/$1_w" -- "$W/$1.sv" >"$W/$1.log" 2>&1; then
    echo "FAIL: $1 compiled; expected error $2" >&2
    cat "$W/$1.log" >&2
    exit 1
  fi
  grep -q "\"code\":\"$2\"" "$W/$1.log" || { echo "FAIL: $1 did not report $2" >&2; cat "$W/$1.log" >&2; exit 1; }
}
expect_error item case-nonconst-xz '
module nx(input [1:0] s, input sig, output logic y);
  always_comb case (s) {sig, 1'"'"'bx}: y = 1; default: y = 0; endcase
endmodule'
expect_error eqpat unsupported-wildcard-eq '
module ep(input [1:0] s, input [1:0] p, output y);
  assign y = s ==? p;
endmodule'
echo PASS
