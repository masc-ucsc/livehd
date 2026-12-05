// :test: warning
// :warning: clock input .clk. of .ccir_sub. is bound to a constant.*register .q. of .ccir_sub.*simplified away
// :verilog_re: assign q = \{1'bx,1'bx,1'bx,1'bx\}
// :verilog_re: always @\(posedge clk
// User ruling 2026-12-04: blocks tie a clock off to disable logic. `u1` ties
// the clock of ccir_sub's `always @(posedge clk)` flop to 1'b0, so `q1` never
// updates: a warning, and that instance gets its own copy of ccir_sub with the
// register simplified away (it reads `x`). `u2` keeps its register.
module ccir_sub(input clk, input [3:0] d, output reg [3:0] q);
  always @(posedge clk) q <= d;
endmodule

module const_clock_instance_warn(input clk, input [3:0] d, output [3:0] q1, output [3:0] q2);
  ccir_sub u1(.clk(1'b0), .d(d), .q(q1));
  ccir_sub u2(.clk(clk), .d(d), .q(q2));
endmodule
