// Reference mapping for 06_both_fa_xor4.prp in lhdfake2n base cells (revmap search seed 1183).
// Reference: area 0.120960, delay 51.14 ps.
// BSYN default when generated: area 0.209664, delay 55.96 ps (area*delay^2 x2.08).
module top(
   input i1
  ,input i2
  ,input i4
  ,input i5
  ,input i6
  ,input i7
  ,output n0_q
  ,output n1_q
  ,output n2_q
);
wire g0_o4;
wire g0_o5;
wire g1_o5;
FA g0(
.A(i6)
,.B(i4)
,.C(i7)
,.CO(g0_o4)
,.S(g0_o5)
);
XOR4 g1(
.A(i1)
,.B(i4)
,.C(i2)
,.D(i5)
,.Y(g1_o5)
);
assign n0_q = g0_o4;
assign n1_q = g0_o5;
assign n2_q = g1_o5;
endmodule
