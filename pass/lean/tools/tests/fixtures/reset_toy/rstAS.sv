// The reset toy's spec (tests/reset_all_test.sh): rstA's registers as one channel `step` (rstA's `go`).
module rstAS(input clk, input sel, output ok, output [2:0] c_o, output v_o, output [2:0] k_o);
  reg [2:0] c, k;
  reg v;
  assign ok = 1'b1;
  assign c_o = c;
  assign v_o = v;
  assign k_o = k;
  always @(posedge clk) if (sel == 1'b0) begin c <= c + 3'd1; v <= 1'b1; k <= k ^ c; end
endmodule
