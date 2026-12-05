// :test: warning
// :warning: register .q. of .const_clock_gate_warn. is clocked by a constant.*simplified away
// :verilog_re: assign q = \{1'bx,1'bx,1'bx,1'bx\}
// :verilog_not_re: posedge
// User ruling 2026-12-04: a register whose clock resolves to a constant never
// ticks, also when the constant holds a clock GATE: `clk & EN` with `EN = 0`
// never takes an edge. A warning, and the register is simplified away.
module const_clock_gate_warn(input clk, input [3:0] d, output reg [3:0] q);
  localparam EN = 1'b0;
  wire g = clk & EN;
  always @(posedge g) q <= d;
endmodule
