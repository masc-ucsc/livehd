// Reference mapping for 24_bigger_mux4_fa_nand3.prp in lhdfake2n base cells (revmap search seed 3089).
// Reference: area 0.249984, delay 129.45 ps.
// BSYN default when generated: area 0.580608, delay 115.24 ps (area*delay^2 x1.84).
module top(
   input i0
  ,input i1
  ,input i2
  ,input i3
  ,input i4
  ,input i5
  ,output n2_q
  ,output n4_q
  ,output n0_q
);
wire g0_o7;
wire g1_o4;
wire g1_o5;
wire g2_o4;
wire g3_o7;
MUX4 g0(
.A(i0)
,.B(i4)
,.C(i3)
,.D(i2)
,.S(i5)
,.T(i1)
,.Y(g0_o7)
);
FA g1(
.A(i5)
,.B(i2)
,.C(g0_o7)
,.CO(g1_o4)
,.S(g1_o5)
);
NAND3 g2(
.A(g0_o7)
,.B(i2)
,.C(i3)
,.Y(g2_o4)
);
MUX4 g3(
.A(i5)
,.B(i4)
,.C(i3)
,.D(g2_o4)
,.S(g1_o4)
,.T(i0)
,.Y(g3_o7)
);
assign n2_q = g1_o5;
assign n4_q = g3_o7;
assign n0_q = g0_o7;
endmodule
