#!/usr/bin/env bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
set -euo pipefail
LHD="${LHD:-lhd/lhd}"
[ -x "$LHD" ] || LHD="./bazel-bin/lhd/lhd"
W=$(mktemp -d "${TEST_TMPDIR:-/tmp}/flatbus.XXXXXX")
trap 'rm -rf "$W"' EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }

cat >"$W/fsb.sv" <<'SV'
package fsb_pkg;
  typedef struct packed {
    logic [3:0] id;
    logic [7:0] data;
  } r_t;
  typedef struct packed {
    logic ar_ready;
    logic r_valid;
    r_t   r;
  } rsp_t;
endpackage

module fsb_leaf (
    input  logic          clk_i,
    input  logic          rst_ni,
    output logic          ar_valid_o,
    input  fsb_pkg::rsp_t rsp_i,
    output logic [7:0]    cnt_o,
    output logic [7:0]    acc_o
);
  logic       req_q;
  logic [7:0] cnt_q, acc_q;
  wire        gnt = req_q & rsp_i.ar_ready;
  assign ar_valid_o = req_q;
  assign cnt_o      = cnt_q;
  assign acc_o      = acc_q;
  always_ff @(posedge clk_i) begin
    if (!rst_ni) begin
      req_q <= 1'b0;
      cnt_q <= '0;
      acc_q <= '0;
    end else begin
      req_q <= 1'b1;
      if (gnt) cnt_q <= cnt_q + 8'd1;
      if (gnt & rsp_i.r_valid) acc_q <= acc_q ^ rsp_i.r.data;
    end
  end
endmodule

module fsb_wrap (
    input  logic          clk_i,
    input  logic          rst_ni,
    output logic          ar_valid_o,
    input  fsb_pkg::rsp_t rsp_i,
    output logic [7:0]    cnt_o,
    output logic [7:0]    acc_o
);
  fsb_leaf i_leaf (.clk_i, .rst_ni, .ar_valid_o, .rsp_i, .cnt_o, .acc_o);
endmodule

module fsb_adapter (
    input  logic v_i,
    output logic rdy_o
);
  assign rdy_o = v_i;
endmodule

module struct_flat_split (
    input  logic       clk_i,
    input  logic       rst_ni,
    input  logic [7:0] d_i,
    output logic [7:0] cnt_o,
    output logic [7:0] acc_o,
    output logic       rdy_o
);
  logic          v, s_rdy;
  fsb_pkg::rsp_t rsp;
  fsb_wrap i_core (.clk_i, .rst_ni, .ar_valid_o(v), .rsp_i(rsp), .cnt_o, .acc_o);
  fsb_adapter i_ad (.v_i(v), .rdy_o(s_rdy));
  always_comb begin
    rsp          = '0;
    rsp.ar_ready = s_rdy;
    rsp.r_valid  = s_rdy;
    rsp.r.data   = d_i;
  end
  assign rdy_o = rsp.ar_ready;
endmodule
SV

cat >"$W/ref.sv" <<'SV'
module struct_flat_ref (
    input  logic       clk_i,
    input  logic       rst_ni,
    input  logic [7:0] d_i,
    output logic [7:0] cnt_o,
    output logic [7:0] acc_o,
    output logic       rdy_o
);
  logic       req_q;
  logic [7:0] cnt_q, acc_q;
  always_ff @(posedge clk_i) begin
    if (!rst_ni) begin
      req_q <= 1'b0;
      cnt_q <= '0;
      acc_q <= '0;
    end else begin
      req_q <= 1'b1;
      if (req_q) cnt_q <= cnt_q + 8'd1;
      if (req_q) acc_q <= acc_q ^ d_i;
    end
  end
  assign cnt_o = cnt_q;
  assign acc_o = acc_q;
  assign rdy_o = req_q;
endmodule
SV

for t in struct_flat_split:fsb struct_flat_ref:ref; do
  top=${t%%:*}
  src=${t##*:}
  "$LHD" compile "$W/$src.sv" --top "$top" --emit-dir "lg:$W/lg_$src/" --emit "verilog:$W/$src.v" --workdir "$W/c_$src" \
    --emit diagnostics:"$W/c_$src.jsonl" >"$W/c_$src.log" 2>&1 || { cat "$W/c_$src.log"; fail "$top: compile"; }
done

if grep -q 'unresolved-ref' "$W/c_fsb.jsonl"; then
  grep 'unresolved-ref' "$W/c_fsb.jsonl" >&2
  fail "flat-bus struct read before its writer: an unresolved reference"
fi
echo "ok flat-bus struct read before its writer: no unresolved reference"

if grep -n "'bx\|'sb1?" "$W/fsb.v" >"$W/xbits.txt"; then
  head -5 "$W/xbits.txt" >&2
  fail "flat-bus struct read before its writer: X in the netlist ($(wc -l <"$W/xbits.txt") lines)"
fi
echo "ok flat-bus struct read before its writer: no X in the netlist"

for t in struct_flat_split:fsb struct_flat_ref:ref; do
  top=${t%%:*}
  src=${t##*:}
  cat >"$W/tb_$src.prp" <<PRP
const dut_m = import("lg:$top")
test $top.values {
  mut t = dut_m
  mut req:U8 = 0
  mut cnt:U8 = 0
  mut acc:U8 = 0
  tick 64 {
    const rst = clock >= 1 and clock < 3
    const dd = (clock * 7 + 3) & 255
    t.rst_ni = not rst
    t.d_i = dd
    if rst {
      req = 0
      cnt = 0
      acc = 0
    } else {
      if req == 1 {
        wrap cnt += 1
        acc = acc ^ dd
      }
      req = 1
    }
    step
    assert(t.cnt_o == cnt and t.acc_o == acc and t.rdy_o == req, "$top")
    if clock == 63 {
      assert(cnt >= 50, "the model counted")
    }
  }
}
PRP
  "$LHD" sim "lg:$W/lg_$src/" "$W/tb_$src.prp" --workdir "$W/s_$src" --set sim.init_zero=true \
    --set compile.unknown_zero=true >"$W/s_$src.out" 2>&1 || { cat "$W/s_$src.out"; fail "$top: sim"; }
  grep -q '"status":"pass"' "$W/s_$src.out" || { cat "$W/s_$src.out"; fail "$top: sim is not a pass"; }
  echo "ok $top: values"
done

"$LHD" lec --set formal.effort=proof --impl "verilog:$W/fsb.v" --impl-top struct_flat_split --ref "verilog:$W/ref.sv" \
  --ref-top struct_flat_ref --workdir "$W/lec" --result-json "$W/lec.json" >"$W/lec.log" 2>&1 \
  || { tail -5 "$W/lec.log"; fail "flat-bus struct read before its writer: LEC run"; }
grep -q '"verdict":"proven-' "$W/lec.json" \
  || { cat "$W/lec.json"; fail "flat-bus struct read before its writer: not proven equivalent to the struct-free reference"; }
echo "ok flat-bus struct read before its writer: proven equivalent to the struct-free reference"
echo "PASS slang_struct_flat_bus_split"
