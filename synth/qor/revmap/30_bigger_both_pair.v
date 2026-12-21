// Reference mapping for 30_bigger_both_pair.prp in lhdfake2n base cells (revmap search seed 2632).
// Reference: area 0.088704, delay 34.48 ps.
// BSYN default when generated: area 0.217728, delay 28.53 ps (area*delay^2 x1.68).
module top(
   input i1
  ,input i2
  ,input i4
  ,input i5
  ,input i8
  ,output n0_q
  ,output n1_q
  ,output n2_q
  ,output n3_q
);
wire g0_o3;
wire g0_o4;
wire g1_o5;
wire g1_o6;
BOTH g0(
.A(i4)
,.B(i2)
,.Y(g0_o3)
,.Z(g0_o4)
);
PAIR g1(
.A(i1)
,.B(i4)
,.C(i8)
,.D(i5)
,.Y(g1_o5)
,.Z(g1_o6)
);
assign n0_q = g0_o3;
assign n1_q = g0_o4;
assign n2_q = g1_o5;
assign n3_q = g1_o6;
endmodule
