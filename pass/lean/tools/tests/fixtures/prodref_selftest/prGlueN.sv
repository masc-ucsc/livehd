// prodref toy: the glue to prEn (the low bits only); its invariant: a full buffer holds a word
// whose top bit is 0.
module prGlueN(input a0_f, input a1_whi, input [2:0] a2_wlo, input b0_f, input b1_whi,
               input [2:0] b2_wlo, output [1:0] cnt, output [2:0] lo0, output [2:0] lo1, output inv);
  assign cnt = {1'b0, a0_f} + {1'b0, b0_f};
  assign lo0 = b0_f ? b2_wlo : (a0_f ? a2_wlo : 3'd0);
  assign lo1 = (a0_f && b0_f) ? a2_wlo : 3'd0;
  assign inv = !(a0_f && a1_whi) && !(b0_f && b1_whi);
endmodule
