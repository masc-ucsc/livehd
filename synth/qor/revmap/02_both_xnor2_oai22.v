// Reference mapping for 02_both_xnor2_oai22.prp in lhdfake2n base cells (revmap search seed 3797).
// Reference: area 0.096768, delay 26.80 ps.
// BSYN default when generated: area 0.169344, delay 34.55 ps (area*delay^2 x2.91).
module top(
   input i0
  ,input i1
  ,input i2
  ,input i3
  ,output n1_q
  ,output n0_q
);
wire g0_XNOR2_o3;
wire bs0_5_o3;
wire bs0_6_o5;
XNOR2 g0_XNOR2(
.A(i2)
,.B(i0)
,.Y(g0_XNOR2_o3)
);
XNOR2 bs0_5(
.A(i2)
,.B(i0)
,.Y(bs0_5_o3)
);
OAI22 bs0_6(
.A(i3)
,.B(i2)
,.C(i1)
,.D(bs0_5_o3)
,.Y(bs0_6_o5)
);
assign n1_q = bs0_6_o5;
assign n0_q = g0_XNOR2_o3;
endmodule
