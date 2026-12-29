// The spellings of three bit counts that pass.aegraph turns into one Popcount (pass/aegraph/rules/count.cpp), one output
// each. WRONG changes one bit of each group: lhd_aegraph_count_test.sh checks that the LEC sees it.
`ifndef WRONG
`define WRONG 0
`endif
module aegraph_count #(parameter N = 24) (
    input  [N-1:0] v,
    input          word,
    output [5:0]   loop_guarded,
    output [5:0]   loop_plain,
    output [5:0]   fields,
    output         pow2,
    output         pow2_and,
    output         pow2_or_zero,
    output         pow2_count,
    output [5:0]   first_one,
    output [5:0]   first_zero,
    output [5:0]   last_one,
    output         picked
);
  // A guarded increment per bit, half of the bits under one more guard.
  reg [5:0] g, p, c1, c0, m1;
  integer i;
  always @* begin
    g = 0;
    for (i = 0; i < N; i = i + 1) if (v[i] && (i < N / 2 || !word)) g = g + 1;
    if (`WRONG && v == {1'b1, {N - 2{1'b0}}, 1'b1}) g = g + 1;
  end
  assign loop_guarded = g;

  always @* begin
    p = 0;
    for (i = 0; i < N; i = i + 1) p = p + v[i];
  end
  assign loop_plain = p;

  // Shift and mask: two-bit, four-bit, eight-bit fields, then the bytes.
  function [5:0] swar(input [N-1:0] x);
    reg [31:0] t;
    begin
      t = {{32 - N{1'b0}}, x};
      t = t - ((t >> 1) & 32'h55555555);
      t = (t & 32'h33333333) + ((t >> 2) & 32'h33333333);
      t = (t + (t >> 4)) & 32'h0F0F0F0F;
      t = t + (t >> 8);
      t = t + (t >> 16);
      swar = t[5:0];
    end
  endfunction
  assign fields = swar(v);

  wire [N-1:0] below = v - 1'b1;
  assign pow2         = (v ^ below) > below;
  assign pow2_and     = v != 0 && (v & below) == 0;
  assign pow2_or_zero = (v & below) == 0;
  assign pow2_count   = swar(v) == 6'd1;

  // Priority loops over the bits of one word.
  always @* begin
    c1 = N;
    for (i = N - 1; i >= 0; i = i - 1) if (v[i]) c1 = i;
    c0 = N;
    for (i = N - 1; i >= 0; i = i - 1) if (!v[i]) c0 = i;
    m1 = 0;
    for (i = 0; i < N; i = i + 1) if (v[i]) m1 = i;
  end
  assign first_one  = c1;
  assign first_zero = c0;
  assign last_one   = m1;

  // A constant against a choice of two constants is the choice, or its complement.
  wire [3:0] code = word ? 4'd9 : 4'd3;
  assign picked = code > 4'd5;
endmodule

// What the rules leave as written.
module aegraph_kept (
    input             clk,
    input             rst,
    input      [31:0] v,
    input             a,
    input             b,
    output     [ 5:0] digits,
    output reg [ 7:0] state,
    output     [31:0] running
);
  // The trailing-zero count that subtracts one power of two per test: the bits of the result are already apart.
  reg [31:0] x;
  reg [5:0]  c;
  always @* begin
    x = v & -v;
    c = 6'd32;
    if (|x) c = c - 6'd1;
    if (|(x & 32'h0000FFFF)) c = c - 6'd16;
    if (|(x & 32'h00FF00FF)) c = c - 6'd8;
    if (|(x & 32'h0F0F0F0F)) c = c - 6'd4;
    if (|(x & 32'h33333333)) c = c - 6'd2;
    if (|(x & 32'h55555555)) c = c - 6'd1;
  end
  assign digits = c;

  // Two conditional adds of a register: the muxes are its enable.
  always @(posedge clk) begin
    if (rst) state = 0;
    else begin
      if (a) state = state + v[7:0];
      if (b) state = state + v[15:8];
    end
  end

  // Every count is read: counting each prefix on its own would repeat the bits.
  reg [31:0] r;
  reg [5:0]  n;
  integer i;
  always @* begin
    n = 0;
    for (i = 0; i < 32; i = i + 1) begin
      n = n + v[i];
      r[i] = n[1];
    end
  end
  assign running = r;
endmodule
