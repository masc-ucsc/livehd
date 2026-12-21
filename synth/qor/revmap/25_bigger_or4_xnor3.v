// Reference mapping for 25_bigger_or4_xnor3.prp in lhdfake2n base cells (revmap search seed 3041).
// Reference: area 0.080640, delay 71.18 ps.
// BSYN default when generated: area 0.161280, delay 68.20 ps (area*delay^2 x1.84).
module top(
   input i0
  ,input i5
  ,input i6
  ,input i7
  ,input i8
  ,output n1_q
);
wire g0_o5;
wire g1_o4;
OR4 g0(
.A(i6)
,.B(i8)
,.C(i5)
,.D(i7)
,.Y(g0_o5)
);
XNOR3 g1(
.A(i7)
,.B(i0)
,.C(g0_o5)
,.Y(g1_o4)
);
assign n1_q = g1_o4;
endmodule
