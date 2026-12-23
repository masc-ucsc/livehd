module top(input [7:0] x,y, output [7:0] z);
  assign z = (x & 8'd15) ^ (y | 8'd32);
endmodule
