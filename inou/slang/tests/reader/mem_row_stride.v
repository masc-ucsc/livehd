// The padded binary row selector can reach 3, outside the three physical rows.
module mem_row_stride(input clk, input we, input [1:0] row, input [3:0] d, output [3:0] q);
  reg [3:0] words [0:2][0:3];
  always @(posedge clk)
    if (we) words[row][0] <= d;
  assign q = words[row][0];
endmodule
