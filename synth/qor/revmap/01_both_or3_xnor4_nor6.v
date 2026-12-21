// Reference mapping for 01_both_or3_xnor4_nor6.prp in lhdfake2n base cells (revmap search seed 1574).
// Reference: area 0.193536, delay 131.80 ps.
// BSYN default when generated: area 0.290304, delay 226.82 ps (area*delay^2 x4.44).
module top(
   input i0
  ,input i1
  ,input i2
  ,input i3
  ,output n2_q
  ,output n3_q
  ,output n4_q
  ,output n1_q
);
wire g0_o4;
wire g1_o5;
wire g2_o7;
wire g3_o2;
wire g4_o2;
OR3 g0(
.A(i3)
,.B(i2)
,.C(i1)
,.Y(g0_o4)
);
XNOR4 g1(
.A(i3)
,.B(g0_o4)
,.C(i1)
,.D(i2)
,.Y(g1_o5)
);
NOR6 g2(
.A(i1)
,.B(i2)
,.C(g1_o5)
,.D(i3)
,.E(g0_o4)
,.F(i0)
,.Y(g2_o7)
);
B03 g3(
.A(i2)
,.Y(g3_o2)
);
B17 g4(
.A(g0_o4)
,.Y(g4_o2)
);
assign n2_q = g2_o7;
assign n3_q = g3_o2;
assign n4_q = g4_o2;
assign n1_q = g1_o5;
endmodule
