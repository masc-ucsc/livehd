// Reference mapping for 04_both_ha_fork_nor3.prp in lhdfake2n base cells (revmap search seed 1302).
// Reference: area 0.120960, delay 46.61 ps.
// BSYN default when generated: area 0.129024, delay 68.84 ps (area*delay^2 x2.33).
module top(
   input i2
  ,input i3
  ,input i4
  ,input i5
  ,output n1_q
  ,output n3_q
  ,output n4_q
  ,output n2_q
);
wire g0_o3;
wire g0_o4;
wire g1_o2;
wire g1_o3;
wire g2_o4;
HA g0(
.A(i3)
,.B(i4)
,.S(g0_o3)
,.CO(g0_o4)
);
FORK g1(
.A(i2)
,.Y(g1_o2)
,.Z(g1_o3)
);
NOR3 g2(
.A(g0_o3)
,.B(i5)
,.C(g1_o2)
,.Y(g2_o4)
);
assign n1_q = g0_o4;
assign n3_q = g1_o3;
assign n4_q = g2_o4;
assign n2_q = g1_o2;
endmodule
