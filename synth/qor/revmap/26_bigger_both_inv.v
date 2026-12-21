// Reference mapping for 26_bigger_both_inv.prp in lhdfake2n base cells (revmap search seed 3280).
// Reference: area 0.064512, delay 34.15 ps.
// BSYN default when generated: area 0.129024, delay 32.13 ps (area*delay^2 x1.77).
module top(
   input i3
  ,input i4
  ,output n0_q
  ,output n1_q
  ,output n2_q
);
wire g0_o3;
wire g0_o4;
wire g1_o2;
BOTH g0(
.A(i4)
,.B(i3)
,.Y(g0_o3)
,.Z(g0_o4)
);
I09 g1(
.A(i3)
,.Y(g1_o2)
);
assign n0_q = g0_o3;
assign n1_q = g0_o4;
assign n2_q = g1_o2;
endmodule
