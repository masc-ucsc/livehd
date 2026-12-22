#!/usr/bin/env bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
set -euo pipefail
LHD="${LHD:-lhd/lhd}"
[ -x "$LHD" ] || LHD="./bazel-bin/lhd/lhd"
W=$(mktemp -d "${TEST_TMPDIR:-/tmp}/genwire.XXXXXX")
trap 'rm -rf "$W"' EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }

cat >"$W/arms.sv" <<'SV'
module rdy_unit(input logic in_valid, input logic [3:0] x, output logic rdy);
  assign rdy = in_valid & (x[0] ^ x[3]);
endmodule

module fsm_gen_inst(input logic clk, input logic rst_n, input logic v, input logic [3:0] x,
                    output logic o, output logic st);
  enum logic {READY, STALL} state_q, state_d;
  if (1) begin : g
    logic in_ready, in_valid;
    always_comb begin
      o        = 1'b0;
      in_valid = 1'b0;
      state_d  = state_q;
      unique case (state_q)
        READY: begin
          o        = 1'b1;
          in_valid = v;
          if (v & ~in_ready) begin
            o       = 1'b0;
            state_d = STALL;
          end
        end
        STALL: begin
          in_valid = 1'b1;
          if (in_ready) begin
            o       = 1'b1;
            state_d = READY;
          end
        end
        default: ;
      endcase
    end
    always_ff @(posedge clk or negedge rst_n) begin
      if (~rst_n) state_q <= READY;
      else state_q <= state_d;
    end
    rdy_unit u_rdy (.in_valid(in_valid), .x(x), .rdy(in_ready));
  end
  assign st = state_q;
endmodule

module fsm_gen_assign(input logic clk, input logic rst_n, input logic v, input logic [3:0] x,
                      output logic o, output logic st);
  enum logic {READY, STALL} state_q, state_d;
  if (1) begin : g
    logic in_ready, in_valid;
    always_comb begin
      o        = 1'b0;
      in_valid = 1'b0;
      state_d  = state_q;
      unique case (state_q)
        READY: begin
          o        = 1'b1;
          in_valid = v;
          if (v & ~in_ready) begin
            o       = 1'b0;
            state_d = STALL;
          end
        end
        STALL: begin
          in_valid = 1'b1;
          if (in_ready) begin
            o       = 1'b1;
            state_d = READY;
          end
        end
        default: ;
      endcase
    end
    always_ff @(posedge clk or negedge rst_n) begin
      if (~rst_n) state_q <= READY;
      else state_q <= state_d;
    end
    assign in_ready = in_valid & (x[0] ^ x[3]);
  end
  assign st = state_q;
endmodule

module fsm_lanes(input logic clk, input logic rst_n, input logic v, input logic [3:0] x,
                 output logic [1:0] o, output logic [1:0] st);
  for (genvar i = 0; i < 2; i++) begin : lane
    logic [3:0] xl;
    assign xl = x ^ 4'(i);
    if (1) begin : g
      logic state_q, state_d;
      logic in_ready, in_valid;
      always_comb begin
        o[i]     = 1'b0;
        in_valid = 1'b0;
        state_d  = state_q;
        unique case (state_q)
          1'b0: begin
            o[i]     = 1'b1;
            in_valid = v;
            if (v & ~in_ready) begin
              o[i]    = 1'b0;
              state_d = 1'b1;
            end
          end
          1'b1: begin
            in_valid = 1'b1;
            if (in_ready) begin
              o[i]    = 1'b1;
              state_d = 1'b0;
            end
          end
          default: ;
        endcase
      end
      always_ff @(posedge clk or negedge rst_n) begin
        if (~rst_n) state_q <= 1'b0;
        else state_q <= state_d;
      end
      rdy_unit u_rdy (.in_valid(in_valid), .x(xl), .rdy(in_ready));
      assign st[i] = state_q;
    end
  end
endmodule

module fsm_top_scope(input logic clk, input logic rst_n, input logic v, input logic [3:0] x,
                     output logic o, output logic st);
  enum logic {READY, STALL} state_q, state_d;
  logic in_ready, in_valid;
  always_comb begin
    o        = 1'b0;
    in_valid = 1'b0;
    state_d  = state_q;
    unique case (state_q)
      READY: begin
        o        = 1'b1;
        in_valid = v;
        if (v & ~in_ready) begin
          o       = 1'b0;
          state_d = STALL;
        end
      end
      STALL: begin
        in_valid = 1'b1;
        if (in_ready) begin
          o       = 1'b1;
          state_d = READY;
        end
      end
      default: ;
    endcase
  end
  always_ff @(posedge clk or negedge rst_n) begin
    if (~rst_n) state_q <= READY;
    else state_q <= state_d;
  end
  rdy_unit u_rdy (.in_valid(in_valid), .x(x), .rdy(in_ready));
  assign st = state_q;
endmodule

module top(input logic clk, input logic rst_n, input logic v, input logic [3:0] x,
           output logic o_a, output logic st_a, output logic o_b, output logic st_b,
           output logic [1:0] o_c, output logic [1:0] st_c, output logic o_d, output logic st_d);
  fsm_gen_inst   a (.clk, .rst_n, .v, .x, .o(o_a), .st(st_a));
  fsm_gen_assign b (.clk, .rst_n, .v, .x, .o(o_b), .st(st_b));
  fsm_lanes      c (.clk, .rst_n, .v, .x, .o(o_c), .st(st_c));
  fsm_top_scope  d (.clk, .rst_n, .v, .x, .o(o_d), .st(st_d));
endmodule
SV

"$LHD" compile "$W/arms.sv" --top top --emit-dir "lg:$W/lg/" --workdir "$W/c" --emit diagnostics:"$W/c.jsonl" \
  >"$W/c.log" 2>&1 || { cat "$W/c.log"; fail "generate-block wires read in case arms: compile"; }

cat >"$W/tb.prp" <<'PRP'
const dut_m = import("lg:top")
test top.arms {
  mut t = dut_m
  mut s0:U8 = 0
  mut s1:U8 = 0
  mut left0:U8 = 0
  mut left1:U8 = 0
  tick 64 {
    const vv = ((clock * 5 + 1) >> 1) & 1
    const xx = (clock * 7 + 3) & 15
    const rst = clock >= 1 and clock < 3
    const k0 = (xx & 1) ^ ((xx >> 3) & 1)
    const k1 = k0 ^ 1
    t.rst_n = not rst
    t.v = vv
    t.x = xx
    if rst {
      s0 = 0
      s1 = 0
    } else {
      if s0 == 0 {
        if vv == 1 and k0 == 0 { s0 = 1 }
      } else {
        if k0 == 1 {
          s0 = 0
          wrap left0 += 1
        }
      }
      if s1 == 0 {
        if vv == 1 and k1 == 0 { s1 = 1 }
      } else {
        if k1 == 1 {
          s1 = 0
          wrap left1 += 1
        }
      }
    }
    mut o0:U8 = k0
    if s0 == 0 {
      o0 = 1
      if vv == 1 and k0 == 0 { o0 = 0 }
    }
    mut o1:U8 = k1
    if s1 == 0 {
      o1 = 1
      if vv == 1 and k1 == 0 { o1 = 0 }
    }
    step
    assert(t.st_d == s0 and t.o_d == o0, "module-scope wire")
    assert(t.st_a == s0 and t.o_a == o0, "generate if, submodule driver")
    assert(t.st_b == s0 and t.o_b == o0, "generate if, assign driver")
    assert(t.st_c == s1 * 2 + s0 and t.o_c == o1 * 2 + o0, "generate for, nested generate if")
    if clock == 63 {
      assert(left0 >= 3 and left1 >= 3, "both models left STALL")
    }
  }
}
PRP
"$LHD" sim "lg:$W/lg/" "$W/tb.prp" --workdir "$W/s" --set sim.init_zero=true --set compile.unknown_zero=true \
  >"$W/s.out" 2>&1 || { cat "$W/s.out"; fail "generate-block wires read in case arms: sim"; }
grep -q '"status":"pass"' "$W/s.out" || { cat "$W/s.out"; fail "generate-block wires read in case arms: not a pass"; }
echo "ok generate-block wires read in case arms: values"

if grep -q 'unresolved-ref' "$W/c.jsonl"; then
  grep 'unresolved-ref' "$W/c.jsonl" >&2
  fail "generate-block wires read in case arms: an unresolved reference"
fi
echo "ok generate-block wires read in case arms: no unresolved reference"
echo "PASS sim_genblock_wire_arms"
