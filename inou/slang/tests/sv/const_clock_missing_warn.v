// :test: warning
// :warning: clock input .clk. of .vmc_sub. is unconnected.*register .q. of .vmc_sub.*simplified away
// :verilog_re: assign q = \{1'bx,1'bx,1'bx,1'bx\}
// :verilog_not_re: posedge
// User ruling 2026-12-04: an omitted (never connected) clock port that reaches
// a register never ticks, like `.clk()`: a warning, and the register is
// simplified away.
module vmc_sub(input clk, input [3:0] d, output reg [3:0] q);
  always @(posedge clk) q <= d;
endmodule

module const_clock_missing_warn(input clk, input [3:0] d, output [3:0] q1);
  vmc_sub u1(.d(d), .q(q1));
endmodule
