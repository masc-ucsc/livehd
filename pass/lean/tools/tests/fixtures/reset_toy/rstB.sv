// The reset toy's negative control (tests/reset_all_test.sh): flop d has no reset, so
// Check.resetAllB refuses it.
module rstB(input clk, input rst_ni, input go, output [2:0] q, output [2:0] d_o);
  reg [2:0] c, d;
  always @(posedge clk or negedge rst_ni) begin
    if (!rst_ni) c <= 3'd0;
    else if (go) c <= c + 3'd1;
  end
  always @(posedge clk) d <= c;
  assign q = c;
  assign d_o = d;
endmodule
