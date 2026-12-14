// prodref toy: the glue from the product of two buffers A -> B to the two-place FIFO. Its inputs
// are the components' flops in order (A's f, whi, wlo, then B's; named so that their sorted order
// is that order). The oldest word is in B. Entries at and above the count read 0.
module prGlue(input a0_f, input a1_whi, input [2:0] a2_wlo, input b0_f, input b1_whi,
              input [2:0] b2_wlo, output [1:0] cnt, output [2:0] lo0, output hi0, output [2:0] lo1,
              output hi1, output inv);
  assign cnt = {1'b0, a0_f} + {1'b0, b0_f};
  assign lo0 = b0_f ? b2_wlo : (a0_f ? a2_wlo : 3'd0);
  assign hi0 = b0_f ? b1_whi : (a0_f ? a1_whi : 1'b0);
  assign lo1 = (a0_f && b0_f) ? a2_wlo : 3'd0;
  assign hi1 = (a0_f && b0_f) ? a1_whi : 1'b0;
  assign inv = 1'b1;
endmodule
