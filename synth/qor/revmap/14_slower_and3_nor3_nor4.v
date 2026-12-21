// Reference mapping for 14_slower_and3_nor3_nor4.prp in lhdfake2n base cells (revmap search seed 3045).
// Reference: area 0.314496, delay 75.75 ps.
// BSYN default when generated: area 0.298368, delay 105.59 ps (area*delay^2 x1.84).
module top(
   input i0
  ,input i1
  ,input i2
  ,input i3
  ,input i4
  ,input i5
  ,input i6
  ,input i7
  ,output n2_q
  ,output n3_q
  ,output n1_q
);
wire g0_AND3_o4;
wire g1_NOR3_o4;
wire g2_NOR4_o5;
wire g3_NAND2_o3;
wire g4_AOI21_o4;
wire g5_MUX4_o7;
wire g6_OR2_o3;
wire g7_AND3_o4;
AND3 g0_AND3(
.A(i2)
,.B(i6)
,.C(i0)
,.Y(g0_AND3_o4)
);
NOR3 g1_NOR3(
.A(i4)
,.B(i7)
,.C(i5)
,.Y(g1_NOR3_o4)
);
NOR4 g2_NOR4(
.A(i1)
,.B(i2)
,.C(i3)
,.D(i0)
,.Y(g2_NOR4_o5)
);
NAND2 g3_NAND2(
.A(g1_NOR3_o4)
,.B(g2_NOR4_o5)
,.Y(g3_NAND2_o3)
);
AOI21 g4_AOI21(
.A(g1_NOR3_o4)
,.B(g2_NOR4_o5)
,.C(i7)
,.Y(g4_AOI21_o4)
);
MUX4 g5_MUX4(
.A(i5)
,.B(i2)
,.C(i7)
,.D(i4)
,.S(i1)
,.T(i6)
,.Y(g5_MUX4_o7)
);
OR2 g6_OR2(
.A(g4_AOI21_o4)
,.B(g5_MUX4_o7)
,.Y(g6_OR2_o3)
);
AND3 g7_AND3(
.A(i7)
,.B(g0_AND3_o4)
,.C(g5_MUX4_o7)
,.Y(g7_AND3_o4)
);
assign n2_q = g6_OR2_o3;
assign n3_q = g7_AND3_o4;
assign n1_q = g3_NAND2_o3;
endmodule
