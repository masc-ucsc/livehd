// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// Several covers of an adder with competing data and select paths.
module many(input clk, input [63:0] a, b, input [9:0] sel, output reg [63:0] q);
  reg [9:0] s;
  wire [63:0] choices [0:9];
  assign choices[0] = a + b;

  genvar i;
  generate
    for (i = 1; i < 10; i = i + 1) begin
      assign choices[i] = s[i] ? (choices[i-1] ^ (a >> i)) : (choices[i-1] & (b << i));
    end
  endgenerate

  always @(posedge clk) begin
    s <= sel;
    q <= s[0] ? choices[9] : choices[8];
  end
endmodule
