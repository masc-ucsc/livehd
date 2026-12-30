// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// Compile with many.v to exercise one sizing decision across eight occurrences.
module bank(input clk, input [511:0] a, b, input [9:0] sel, output [511:0] q);
  for (genvar j = 0; j < 8; j = j + 1) begin
    many tile(clk, a[64*j+:64], b[64*j+:64], sel, q[64*j+:64]);
  end
endmodule
