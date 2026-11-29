#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# Reader oracle for three shapes the mascrtl FPU (lhdsuite fpu) exposed. LEC of
# the Verilog against Pyrope regenerated from it cannot see a reader bug (both
# sides come through the reader), so this test checks KNOWN outputs with
# `lhd sim` on the Verilog-built lg:, plus the emitted Pyrope's shape:
#   1. a package-scope `const` variable (`const T K = 2'b10;`) reads as its
#      initializer -- in a compare, a case item, a casez item concatenation and
#      a package function; it used to read as `?` (silent miscompile of the
#      FPU rounding-mode decode);
#   2. a casez wider than 64 bits (fp_sqrt64.v's {exp, man, sign}) reads; it
#      was rejected as `wide-wildcard-case`;
#   3. a casez that covers every value but has no default (fp_lead0.v's
#      leading-one encoder, here 24 bits wide) is combinational, not a latch.
# Review follow-ups: a package const whose initializer reads another one
# (`B = {K, 2'b01}`), a module-scope const in a casez item, and casez items
# with x bits (narrow and >64 bits: never match, a Bool condition) read
# correctly; a package const the reader cannot fold (an unpacked table, a
# constant function reading another const) and a casez item whose wildcard
# bits are not constant are errors, never a silent `?`.

set -u
LHD=${LHD:-lhd/lhd}
W="${TEST_TMPDIR:-/tmp/slang_const_var_casez_oracle_$$}"
mkdir -p "$W"

{
  cat <<'V'
package pk;
  typedef logic [1:0] T;
  const T K = 2'b10;
  const logic [3:0] M = 4'hA;
  const logic [3:0] B = {K, 2'b01};
  function automatic logic [3:0] mix(input logic [3:0] v);
    return v ^ M;
  endfunction
  function automatic logic [3:0] mixb(input logic [3:0] v);
    return v ^ B;
  endfunction
endpackage
module consts(input [1:0] sel, input [3:0] v, output y, output logic [1:0] r, output logic [2:0] w,
              output [3:0] z, output [3:0] f, output [3:0] b, output [3:0] g, output logic [1:0] u);
  import pk::*;
  const logic [1:0] MK = 2'b01;
  assign b = v ^ B;
  assign g = mixb(v);
  always_comb begin
    casez ({v[1], sel})
      {1'b?, MK}: u = 2'd1;
      3'bx10:     u = 2'd3;
      default:    u = 2'd2;
    endcase
  end
  assign y = (sel == K);
  always_comb begin
    case (sel)
      K: r = 2'd3;
      2'b01: r = 2'd1;
      default: r = 2'd0;
    endcase
  end
  always_comb begin
    casez ({v[0], sel})
      {1'b?, K}: w = 3'd5;
      {1'b1, 2'b0?}: w = 3'd6;
      default: w = 3'd7;
    endcase
  end
  assign z = v ^ M;
  assign f = mix(v);
endmodule
module wide(input [10:0] e, input [63:0] m, input s, output logic [1:0] y);
  always_comb begin
    casez ({e, m, s})
      {76{1'bx}}:                            y = 2'd3;
      {11'h000, 64'b0, 1'b?}:                y = 2'd0;
      {11'h7FF, 64'h8000000000000000, 1'b0}: y = 2'd1;
      {11'h7FF, 64'b?, 1'b?}:                y = 2'd2;
      default:                               y = 2'd3;
    endcase
  end
endmodule
V
  echo "module lead1(input [23:0] d, output reg [4:0] y);"
  echo "  always @(*) begin"
  echo "    casez (d)"
  for i in $(seq 23 -1 0); do
    z=$(printf '%*s' $((23 - i)) '' | tr ' ' 0)
    q=$(printf '%*s' "$i" '' | tr ' ' '?')
    echo "      24'b${z}1${q}: y = 5'd$((23 - i));"
  done
  echo "      24'b000000000000000000000000: y = 5'd24;"
  echo "    endcase"
  echo "  end"
  echo "endmodule"
  cat <<'V'
module oracle_top(input [1:0] sel, input [3:0] v, input [10:0] e, input [63:0] m, input s, input [23:0] d,
                  output y, output [1:0] r, output [2:0] w, output [3:0] z, output [3:0] f,
                  output [3:0] b, output [3:0] g, output [1:0] u, output [1:0] wy, output [4:0] ly);
  consts c(.sel(sel), .v(v), .y(y), .r(r), .w(w), .z(z), .f(f), .b(b), .g(g), .u(u));
  wide   x(.e(e), .m(m), .s(s), .y(wy));
  lead1  l(.d(d), .y(ly));
endmodule
V
} >"$W/oracle.sv"

"$LHD" compile verilog --top oracle_top --emit-dir "pyrope:$W/prp" --workdir "$W/cp" -q -- "$W/oracle.sv" >"$W/cp.log" 2>&1 \
  || { echo "FAIL: reading the Verilog (Pyrope emit) failed" >&2; cat "$W/cp.log" >&2; exit 1; }
if grep -n 'latch' "$W/prp/lead1.prp"; then
  echo "FAIL: the complete 24-bit casez was lowered as a latch" >&2
  cat "$W/prp/lead1.prp" >&2
  exit 1
fi
if grep -n '?' "$W/prp/consts.prp" | grep -v '= 0sb?$'; then
  echo "FAIL: a package const variable still reads as ?" >&2
  cat "$W/prp/consts.prp" >&2
  exit 1
fi

"$LHD" compile verilog --top oracle_top --emit-dir "lg:$W/lg" --workdir "$W/cl" -q -- "$W/oracle.sv" >"$W/cl.log" 2>&1 \
  || { echo "FAIL: reading the Verilog (lg emit) failed" >&2; cat "$W/cl.log" >&2; exit 1; }

cat >"$W/oracle.prp" <<'PRP'
const top = import("lg:oracle_top")
test oracle.known_outputs {
  mut t = top
  tick 64 {
    const sel:U2 = clock & 3
    const v:U4   = (clock >> 2) & 15
    t.sel = sel
    t.v   = v
    // wide casez: walk the four arms
    const k:U2 = clock & 3
    t.e = if k == 0 { 0 } elif k == 3 { 5 } else { 0x7ff }
    t.m = if k == 1 { 0x8000000000000000 } elif k == 2 { 0x8000000000000001 } else { 0 }
    t.s = (clock >> 2) & 1
    // leading-one encoder: one hot at bit (clock % 25), 0 when that is 24
    const b:U5 = clock % 25
    t.d = if b == 24 { 0 } else { 1 << b }
    step
    assert(t.y == (if sel == 2 { 1 } else { 0 }), "pkg const compare")
    assert(t.r == (if sel == 2 { 3 } elif sel == 1 { 1 } else { 0 }), "pkg const case item")
    assert(t.w == (if sel == 2 { 5 } elif (v & 1) == 1 and sel <= 1 { 6 } else { 7 }), "pkg const casez item")
    assert(t.z == (v ^ 10), "pkg const operand")
    assert(t.f == (v ^ 10), "pkg const in a package function")
    assert(t.b == (v ^ 9), "chained pkg const")
    assert(t.g == (v ^ 9), "chained pkg const in a package function")
    assert(t.u == (if sel == 1 { 1 } else { 2 }), "module const casez item, x item never matches")
    const s:U1 = (clock >> 2) & 1
    assert(t.wy == (if k == 0 { 0 } elif k == 1 and s == 0 { 1 } elif k == 1 or k == 2 { 2 } else { 3 }), "wide casez")
    assert(t.ly == (if b == 24 { 24 } else { 23 - b }), "leading-one casez")
  }
}
PRP
"$LHD" sim "lg:$W/lg" "$W/oracle.prp" --workdir "$W/sim" -q >"$W/sim.log" 2>&1 \
  || { echo "FAIL: lhd sim oracle failed" >&2; cat "$W/sim.log" >&2; exit 1; }
# Not foldable: an error naming the shape, never a silent `?`.
expect_error() {  # name code verilog
  printf '%s\n' "$3" >"$W/$1.sv"
  if "$LHD" compile verilog --emit-dir "pyrope:$W/$1_prp" --workdir "$W/$1_w" -- "$W/$1.sv" >"$W/$1.log" 2>&1; then
    echo "FAIL: $1 compiled; expected error $2" >&2
    cat "$W/$1.log" >&2
    exit 1
  fi
  grep -q "\"code\":\"$2\"" "$W/$1.log" || { echo "FAIL: $1 did not report $2" >&2; cat "$W/$1.log" >&2; exit 1; }
}
expect_error table package-const-not-folded '
package pt;
  const logic [3:0] TBL [4] = '"'"'{4'"'"'h1, 4'"'"'h2, 4'"'"'h4, 4'"'"'h8};
endpackage
module t(input [1:0] i, output [3:0] y);
  import pt::*;
  assign y = TBL[i];
endmodule'
expect_error fnconst package-const-not-folded '
package pf;
  const logic [3:0] M = 4'"'"'hA;
  function automatic logic [3:0] mix(input logic [3:0] v);
    return v ^ M;
  endfunction
  const logic [3:0] D = mix(4'"'"'h1);
endpackage
module fc(input [3:0] v, output [3:0] d);
  import pf::*;
  assign d = D ^ v;
endmodule'
expect_error wild casez-nonconst-wildcard '
module nw(input [2:0] s, input sig, output logic [1:0] w);
  always_comb begin
    casez (s)
      {1'"'"'b?, sig, 1'"'"'b1}: w = 2'"'"'d1;
      default: w = 2'"'"'d2;
    endcase
  end
endmodule'
echo PASS
