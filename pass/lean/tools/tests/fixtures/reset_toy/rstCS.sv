// The reset toy's spec (tests/reset_all_test.sh): rstC's registers as one channel `step` (rstC's
// `go`, its response the input x).
module rstCS(input clk, input sel, input [2:0] x, output ok, output [2:0] c_o, output [2:0] m_o);
  reg [2:0] c, m;
  assign ok = 1'b1;
  assign c_o = c;
  assign m_o = m;
  always @(posedge clk) if (sel == 1'b0) begin c <= c + 3'd1; m <= m ^ x; end
endmodule
