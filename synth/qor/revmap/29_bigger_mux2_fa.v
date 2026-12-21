// Reference mapping for 29_bigger_mux2_fa.prp in lhdfake2n base cells (revmap search seed 1823).
// Reference: area 0.112896, delay 73.14 ps.
// BSYN default when generated: area 0.193536, delay 73.14 ps (area*delay^2 x1.71).
module top(
   input i0
  ,input i1
  ,input i2
  ,input i3
  ,input i4
  ,output n0_q
  ,output n1_q
  ,output n2_q
);
wire g0_o4;
wire g1_o4;
wire g1_o5;
MUX2 g0(
.A(i1)
,.B(i4)
,.S(i3)
,.Y(g0_o4)
);
FA g1(
.A(i0)
,.B(i2)
,.C(i3)
,.CO(g1_o4)
,.S(g1_o5)
);
assign n0_q = g0_o4;
assign n1_q = g1_o4;
assign n2_q = g1_o5;
endmodule
