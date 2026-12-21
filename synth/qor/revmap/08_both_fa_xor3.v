// Reference mapping for 08_both_fa_xor3.prp in lhdfake2n base cells (revmap search seed 3683).
// Reference: area 0.112896, delay 54.61 ps.
// BSYN default when generated: area 0.193536, delay 58.72 ps (area*delay^2 x1.98).
module top(
   input i1
  ,input i3
  ,input i4
  ,input i5
  ,output n0_q
  ,output n1_q
  ,output n2_q
);
wire g0_o4;
wire g0_o5;
wire g1_o4;
FA g0(
.A(i4)
,.B(i3)
,.C(i5)
,.CO(g0_o4)
,.S(g0_o5)
);
XOR3 g1(
.A(i5)
,.B(i1)
,.C(i4)
,.Y(g1_o4)
);
assign n0_q = g0_o4;
assign n1_q = g0_o5;
assign n2_q = g1_o4;
endmodule
