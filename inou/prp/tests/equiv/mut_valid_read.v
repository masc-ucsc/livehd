module mut_valid_read(input start, input [7:0] a, output [8:0] o, output w);
  assign o = start ? {1'b0, a} + 9'd1 : 9'd0;
  assign w = start;
endmodule
