// Reference mapping for 22_bigger_fa_xnor3.prp in lhdfake2n base cells (revmap search seed 3428).
// Reference: area 0.104832, delay 94.38 ps.
// BSYN default when generated: area 0.241920, delay 89.40 ps (area*delay^2 x2.07).
module top(
   input i1
  ,input i2
  ,input i4
  ,output n1_q
  ,output n2_q
  ,output n0_q
);
wire g0_o4;
wire g0_o5;
wire g1_o4;
FA g0(
.A(i2)
,.B(i4)
,.C(i1)
,.CO(g0_o4)
,.S(g0_o5)
);
XNOR3 g1(
.A(i2)
,.B(i4)
,.C(g0_o4)
,.Y(g1_o4)
);
assign n1_q = g0_o5;
assign n2_q = g1_o4;
assign n0_q = g0_o4;
endmodule
