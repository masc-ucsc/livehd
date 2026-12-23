module top(input [3:0] x, input [7:0] y, output [7:0] a,b,c,d);
  assign a = y ^ {4'b0, x ^ 4'd1};
  assign b = (y ^ 8'd7) ^ {4'b0, x};
  assign c = y ^ 8'd7;
  assign d = x[0] ? c : y;
endmodule
