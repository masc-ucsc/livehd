// Reference mapping for 09_both_xor2_nand3_buf.prp in lhdfake2n base cells (revmap search seed 3229).
// Reference: area 0.088704, delay 91.91 ps.
// BSYN default when generated: area 0.137088, delay 101.09 ps (area*delay^2 x1.87).
module top(
   input i0
  ,input i2
  ,input i3
  ,output n1_q
  ,output n2_q
  ,output n0_q
);
wire g0_o3;
wire g1_o4;
wire g2_o2;
XOR2 g0(
.A(i2)
,.B(i3)
,.Y(g0_o3)
);
NAND3 g1(
.A(i0)
,.B(i2)
,.C(g0_o3)
,.Y(g1_o4)
);
B17 g2(
.A(i3)
,.Y(g2_o2)
);
assign n1_q = g1_o4;
assign n2_q = g2_o2;
assign n0_q = g0_o3;
endmodule
