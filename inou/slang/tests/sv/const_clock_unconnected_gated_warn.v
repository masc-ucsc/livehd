// :test: warning
// :warning: clock input .clk. of .cug_sub. is unconnected.*register .q. of .cug_sub.*simplified away
// :verilog_re: assign q = \{1'bx,1'bx,1'bx,1'bx\}
// :verilog_not_re: posedge
// User ruling 2026-12-04: an unconnected clock never ticks, gated or not:
// `.clk()` reaching a register through a latch ICG is warned about and
// simplified away like a tied-off one.
module cug_sub(input clk, input en, input [3:0] d, output reg [3:0] q);
  reg en_l;
  always_latch if (!clk) en_l = en;
  wire g = clk & en_l;
  always @(posedge g) q <= d;
endmodule

module const_clock_unconnected_gated_warn(input en, input [3:0] d, output [3:0] q);
  cug_sub u1(.clk(), .en(en), .d(d), .q(q));
endmodule
