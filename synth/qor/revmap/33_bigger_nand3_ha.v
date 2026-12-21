// Reference mapping for 33_bigger_nand3_ha.prp in lhdfake2n base cells (revmap search seed 1896).
// Reference: area 0.080640, delay 62.99 ps.
// BSYN default when generated: area 0.258048, delay 45.05 ps (area*delay^2 x1.64).
module top(
   input i0
  ,input i1
  ,input i2
  ,output n1_q
  ,output n2_q
  ,output n0_q
);
wire g0_o4;
wire g4_o3;
wire g4_o4;
NAND3 g0(
.A(i1)
,.B(i2)
,.C(i0)
,.Y(g0_o4)
);
HA g4(
.A(g0_o4)
,.B(i1)
,.S(g4_o3)
,.CO(g4_o4)
);
assign n1_q = g4_o3;
assign n2_q = g4_o4;
assign n0_q = g0_o4;
endmodule
