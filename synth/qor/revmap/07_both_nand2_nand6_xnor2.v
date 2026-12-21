// Reference mapping for 07_both_nand2_nand6_xnor2.prp in lhdfake2n base cells (revmap search seed 2233).
// Reference: area 0.338688, delay 53.12 ps.
// BSYN default when generated: area 0.443520, delay 65.59 ps (area*delay^2 x2.00).
module top(
   input i0
  ,input i2
  ,input i3
  ,input i4
  ,input i5
  ,input i6
  ,output n2_q
  ,output n3_q
  ,output n4_q
  ,output n5_q
  ,output n6_q
  ,output n7_q
  ,output n8_q
  ,output n9_q
  ,output n10_q
  ,output n1_q
);
wire g0_NAND2_o3;
wire g1_NAND6_o7;
wire g3_XNOR2_o3;
wire bs0_0_o7;
wire bs1_0_o7;
wire xf44_B06_o2;
wire g4_AND2_o3;
NAND2 g0_NAND2(
.A(i6)
,.B(i3)
,.Y(g0_NAND2_o3)
);
NAND6 g1_NAND6(
.A(i6)
,.B(i3)
,.C(i2)
,.D(i0)
,.E(i5)
,.F(i4)
,.Y(g1_NAND6_o7)
);
XNOR2 g3_XNOR2(
.A(i3)
,.B(i5)
,.Y(g3_XNOR2_o3)
);
NAND6 bs0_0(
.A(i6)
,.B(i3)
,.C(i2)
,.D(i0)
,.E(i5)
,.F(i4)
,.Y(bs0_0_o7)
);
AND6 bs1_0(
.A(i6)
,.B(i3)
,.C(i2)
,.D(i0)
,.E(i5)
,.F(i4)
,.Y(bs1_0_o7)
);
B06 xf44_B06(
.A(g1_NAND6_o7)
,.Y(xf44_B06_o2)
);
AND2 g4_AND2(
.A(bs0_0_o7)
,.B(g3_XNOR2_o3)
,.Y(g4_AND2_o3)
);
assign n2_q = g0_NAND2_o3;
assign n3_q = g4_AND2_o3;
assign n4_q = xf44_B06_o2;
assign n5_q = xf44_B06_o2;
assign n6_q = xf44_B06_o2;
assign n7_q = xf44_B06_o2;
assign n8_q = bs1_0_o7;
assign n9_q = xf44_B06_o2;
assign n10_q = xf44_B06_o2;
assign n1_q = xf44_B06_o2;
endmodule
