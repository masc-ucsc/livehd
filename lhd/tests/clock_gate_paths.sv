// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
module top(input clk, a, b, sel, en, input signed [15:0] d,
           output reg [7:0] nested, clipped, swapped, shifted,
           output reg signed [7:0] part, output signed [11:0] widened);
  assign widened = part;
  always_ff @(posedge clk) begin
    nested[3:0] <= d[7:4];
    nested[7:4] <= sel ? (a ? d[15:12] : nested[7:4]) : (b ? d[11:8] : nested[7:4]);
    part[0] <= d[0];
    part[7:1] <= en ? d[10:4] : part[7:1];
    clipped <= a ? d[12:5] : {2'b0, clipped[5:0]};
    shifted <= en ? d[7:0] : (shifted >> 1);
    swapped <= a ? d[15:8] : {swapped[3:0], swapped[7:4]};
  end
endmodule
