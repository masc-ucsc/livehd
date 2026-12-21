// Reference mapping for 27_bigger_and4_inv.prp in lhdfake2n base cells (revmap search seed 2959).
// Reference: area 0.072576, delay 50.70 ps.
// BSYN default when generated: area 0.137088, delay 48.70 ps (area*delay^2 x1.74).
module top(
   input i1
  ,input i2
  ,input i3
  ,input i4
  ,output n0_q
  ,output n1_q
);
wire g1_AND4_o5;
wire xf24_B99_o2;
AND4 g1_AND4(
.A(i4)
,.B(i3)
,.C(i2)
,.D(i1)
,.Y(g1_AND4_o5)
);
I09 xf24_B99(
.A(i3)
,.Y(xf24_B99_o2)
);
assign n0_q = g1_AND4_o5;
assign n1_q = xf24_B99_o2;
endmodule
