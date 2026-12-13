// The reset toy (tests/reset_all_test.sh): every flop resets asynchronously, active low, on rst_ni,
// to 0 (c, v) or to a nonzero value (k = 5): Check.resetAllB accepts it.
module rstA(input clk, input rst_ni, input go, output [2:0] q, output v_o, output [2:0] k_o);
  reg [2:0] c, k;
  reg v;
  always @(posedge clk or negedge rst_ni) begin
    if (!rst_ni) begin c <= 3'd0; v <= 1'b0; k <= 3'd5; end
    else if (go) begin c <= c + 3'd1; v <= 1'b1; k <= k ^ c; end
  end
  assign q = c;
  assign v_o = v;
  assign k_o = k;
endmodule
