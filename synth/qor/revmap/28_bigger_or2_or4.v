// Reference mapping for 28_bigger_or2_or4.prp in lhdfake2n base cells (revmap search seed 2424).
// Reference: area 0.080640, delay 90.25 ps.
// BSYN default when generated: area 0.169344, delay 82.14 ps (area*delay^2 x1.74).
module top(
   input i2
  ,input i3
  ,input i4
  ,input i5
  ,input i6
  ,output n1_q
  ,output n0_q
);
wire g0_o3;
wire g1_o5;
OR2 g0(
.A(i6)
,.B(i5)
,.Y(g0_o3)
);
OR4 g1(
.A(i2)
,.B(g0_o3)
,.C(i4)
,.D(i3)
,.Y(g1_o5)
);
assign n1_q = g1_o5;
assign n0_q = g0_o3;
endmodule
