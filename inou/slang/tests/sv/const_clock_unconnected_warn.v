// :test: warning
// :warning: clock input .clk. of .vuc_sub. is unconnected.*register .q. of .vuc_sub.*simplified away
// :verilog_re: assign q = \{1'bx,1'bx,1'bx,1'bx\}
// :verilog_re: always @\(posedge clk
// User ruling 2026-12-04: an UNCONNECTED clock (`.clk()`, read as `0ub?`) that
// reaches a register never ticks, like a constant clock: a warning naming the
// register, which is simplified away in the copy `u1` gets. The name has no
// meaning: the port is a clock because it clocks `q` (an unconnected data port
// named clk is plain X).
module vuc_sub(input clk, input [3:0] d, output reg [3:0] q);
  always @(posedge clk) q <= d;
endmodule

module const_clock_unconnected_warn(input clk, input [3:0] d, output [3:0] q1, output [3:0] q2);
  vuc_sub u1(.clk(), .d(d), .q(q1));
  vuc_sub u2(.clk(clk), .d(d), .q(q2));
endmodule
