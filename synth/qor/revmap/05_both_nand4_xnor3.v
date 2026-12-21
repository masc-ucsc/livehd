// Reference mapping for 05_both_nand4_xnor3.prp in lhdfake2n base cells (revmap search seed 2648).
// Reference: area 0.112896, delay 58.69 ps.
// BSYN default when generated: area 0.201600, delay 64.69 ps (area*delay^2 x2.17).
module top(
   input i1
  ,input i3
  ,input i4
  ,input i5
  ,output n1_q
  ,output n0_q
);
wire g0_NAND4_o5;
wire bs1_0_o5;
wire bs1_1_o4;
NAND4 g0_NAND4(
.A(i5)
,.B(i4)
,.C(i3)
,.D(i1)
,.Y(g0_NAND4_o5)
);
NAND4 bs1_0(
.A(i3)
,.B(i4)
,.C(i5)
,.D(i1)
,.Y(bs1_0_o5)
);
XNOR3 bs1_1(
.A(i3)
,.B(i4)
,.C(bs1_0_o5)
,.Y(bs1_1_o4)
);
assign n1_q = bs1_1_o4;
assign n0_q = g0_NAND4_o5;
endmodule
