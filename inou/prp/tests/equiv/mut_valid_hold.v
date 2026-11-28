module mut_valid_hold(input c, input k, input p, input [7:0] a,
                      output w1, output w2, output w3, output w4, output w5, output [7:0] o);
  assign w1 = !c;
  assign w2 = !k;
  assign w3 = !c | p;
  assign w4 = !k;
  assign w5 = 1'b0;
  assign o  = k ? 8'd0 : a;
endmodule
