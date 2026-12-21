// Reference mapping for 19_slower_mux2_fork_or2.prp in lhdfake2n base cells (revmap search seed 3582).
// Reference: area 0.153216, delay 109.72 ps.
// BSYN default when generated: area 0.080640, delay 166.94 ps (area*delay^2 x1.22).
module top(
   input i0
  ,input i1
  ,input i2
  ,output n0_q
  ,output n1_q
  ,output n3_q
  ,output n4_q
  ,output n2_q
);
wire g1_o4;
wire g2_o4;
wire g3_o2;
wire g3_o3;
wire g4_o3;
MUX2 g1(
.A(i2)
,.B(i1)
,.S(i0)
,.Y(g1_o4)
);
MUX2 g2(
.A(i1)
,.B(i0)
,.S(i2)
,.Y(g2_o4)
);
FORK g3(
.A(i0)
,.Y(g3_o2)
,.Z(g3_o3)
);
OR2 g4(
.A(g3_o2)
,.B(i0)
,.Y(g4_o3)
);
assign n0_q = g1_o4;
assign n1_q = g2_o4;
assign n3_q = g3_o3;
assign n4_q = g4_o3;
assign n2_q = g3_o2;
endmodule
