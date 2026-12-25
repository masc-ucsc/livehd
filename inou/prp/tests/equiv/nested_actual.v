module top(input [7:0] a, b, input take, output [7:0] v);
  assign v = take ? a : b;
endmodule
