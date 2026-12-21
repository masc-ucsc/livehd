// Reference mapping for 23_bigger_mux2_xnor4_nand4.prp in lhdfake2n base cells (revmap search seed 1355).
// Reference: area 0.145152, delay 89.16 ps.
// BSYN default when generated: area 0.322560, delay 82.69 ps (area*delay^2 x1.91).
module top(
   input i0
  ,input i1
  ,input i2
  ,input i3
  ,input i4
  ,output n2_q
  ,output n3_q
  ,output n1_q
);
wire g0_o4;
wire g1_o5;
wire g2_o5;
wire g3_o3;
MUX2 g0(
.A(i3)
,.B(i2)
,.S(i0)
,.Y(g0_o4)
);
XNOR4 g1(
.A(i4)
,.B(g0_o4)
,.C(i3)
,.D(i1)
,.Y(g1_o5)
);
NAND4 g2(
.A(i1)
,.B(i4)
,.C(i2)
,.D(g1_o5)
,.Y(g2_o5)
);
XNOR2 g3(
.A(i3)
,.B(i2)
,.Y(g3_o3)
);
assign n2_q = g2_o5;
assign n3_q = g3_o3;
assign n1_q = g1_o5;
endmodule
