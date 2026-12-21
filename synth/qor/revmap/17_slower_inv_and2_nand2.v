// Reference mapping for 17_slower_inv_and2_nand2.prp in lhdfake2n base cells (revmap search seed 3233).
// Reference: area 0.330624, delay 55.93 ps.
// BSYN default when generated: area 0.306432, delay 65.43 ps (area*delay^2 x1.27).
module top(
   input i0
  ,input i1
  ,input i2
  ,input i3
  ,output n3_q
  ,output n5_q
  ,output n7_q
  ,output n8_q
  ,output n4_q
);
wire g0_I09_o2;
wire g1_I32_o2;
wire g2_AND2_o3;
wire g3_NAND2_o3;
wire g4_NAND3_o4;
wire g5_XNOR3_o4;
wire g6_OAI22_o5;
wire g7_I61_o2;
wire g8_NAND3_o4;
wire xf52_B99_o2;
I09 g0_I09(
.A(i3)
,.Y(g0_I09_o2)
);
I32 g1_I32(
.A(i1)
,.Y(g1_I32_o2)
);
AND2 g2_AND2(
.A(i2)
,.B(i3)
,.Y(g2_AND2_o3)
);
NAND2 g3_NAND2(
.A(i3)
,.B(i0)
,.Y(g3_NAND2_o3)
);
NAND3 g4_NAND3(
.A(i2)
,.B(g0_I09_o2)
,.C(i0)
,.Y(g4_NAND3_o4)
);
XNOR3 g5_XNOR3(
.A(g0_I09_o2)
,.B(g2_AND2_o3)
,.C(g4_NAND3_o4)
,.Y(g5_XNOR3_o4)
);
OAI22 g6_OAI22(
.A(i3)
,.B(i1)
,.C(i2)
,.D(g2_AND2_o3)
,.Y(g6_OAI22_o5)
);
I61 g7_I61(
.A(g6_OAI22_o5)
,.Y(g7_I61_o2)
);
NAND3 g8_NAND3(
.A(g0_I09_o2)
,.B(g1_I32_o2)
,.C(g2_AND2_o3)
,.Y(g8_NAND3_o4)
);
B99 xf52_B99(
.A(g8_NAND3_o4)
,.Y(xf52_B99_o2)
);
assign n3_q = g7_I61_o2;
assign n5_q = g5_XNOR3_o4;
assign n7_q = xf52_B99_o2;
assign n8_q = g3_NAND2_o3;
assign n4_q = g4_NAND3_o4;
endmodule
