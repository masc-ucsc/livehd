// Reference mapping for 15_slower_inv_xnor3_xor3.prp in lhdfake2n base cells (revmap search seed 3360).
// Reference: area 0.483840, delay 43.88 ps.
// BSYN default when generated: area 0.314496, delay 67.74 ps (area*delay^2 x1.55).
module top(
   input i0
  ,input i1
  ,input i2
  ,input i3
  ,input i4
  ,input i5
  ,output n6_q
  ,output n7_q
  ,output n8_q
  ,output n9_q
  ,output n10_q
  ,output n11_q
  ,output n12_q
  ,output n13_q
);
wire g1_I32_o2;
wire g2_XNOR3_o4;
wire g3_XOR3_o4;
wire g5_AND2_o3;
wire g6_AND2_o3;
wire g7_NAND3_o4;
wire bs0_0_o3;
wire bs0_1_o3;
wire bs0_2_o3;
wire bs0_3_o3;
wire bs0_4_o4;
wire bs2_1_o4;
wire bs3_0_o2;
wire bs3_1_o4;
wire xf100_B99_o2;
I32 g1_I32(
.A(i2)
,.Y(g1_I32_o2)
);
XNOR3 g2_XNOR3(
.A(i1)
,.B(i3)
,.C(i5)
,.Y(g2_XNOR3_o4)
);
XOR3 g3_XOR3(
.A(i1)
,.B(i3)
,.C(i5)
,.Y(g3_XOR3_o4)
);
AND2 g5_AND2(
.A(i1)
,.B(g2_XNOR3_o4)
,.Y(g5_AND2_o3)
);
AND2 g6_AND2(
.A(i4)
,.B(g2_XNOR3_o4)
,.Y(g6_AND2_o3)
);
NAND3 g7_NAND3(
.A(i1)
,.B(i4)
,.C(g2_XNOR3_o4)
,.Y(g7_NAND3_o4)
);
XOR2 bs0_0(
.A(i3)
,.B(i5)
,.Y(bs0_0_o3)
);
OR2 bs0_1(
.A(g1_I32_o2)
,.B(bs0_0_o3)
,.Y(bs0_1_o3)
);
XNOR2 bs0_2(
.A(i3)
,.B(i5)
,.Y(bs0_2_o3)
);
OR2 bs0_3(
.A(g1_I32_o2)
,.B(bs0_2_o3)
,.Y(bs0_3_o3)
);
MUX2 bs0_4(
.A(bs0_1_o3)
,.B(bs0_3_o3)
,.S(i1)
,.Y(bs0_4_o4)
);
XNOR3 bs2_1(
.A(i1)
,.B(i3)
,.C(i5)
,.Y(bs2_1_o4)
);
I32 bs3_0(
.A(i4)
,.Y(bs3_0_o2)
);
OR3 bs3_1(
.A(i3)
,.B(bs3_0_o2)
,.C(bs2_1_o4)
,.Y(bs3_1_o4)
);
B99 xf100_B99(
.A(g3_XOR3_o4)
,.Y(xf100_B99_o2)
);
assign n6_q = bs3_1_o4;
assign n7_q = g7_NAND3_o4;
assign n8_q = g5_AND2_o3;
assign n9_q = xf100_B99_o2;
assign n10_q = xf100_B99_o2;
assign n11_q = xf100_B99_o2;
assign n12_q = bs0_4_o4;
assign n13_q = g6_AND2_o3;
endmodule
