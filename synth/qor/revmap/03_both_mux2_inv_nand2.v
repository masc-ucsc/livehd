// Reference mapping for 03_both_mux2_inv_nand2.prp in lhdfake2n base cells (revmap search seed 3678).
// Reference: area 0.120960, delay 66.27 ps.
// BSYN default when generated: area 0.217728, delay 76.79 ps (area*delay^2 x2.42).
module top(
   input i1
  ,input i2
  ,input i3
  ,input i4
  ,output n1_q
  ,output n2_q
  ,output n3_q
  ,output n4_q
  ,output n0_q
);
wire g1_o4;
wire f0_o2;
wire f1_o3;
wire f2_o2;
wire f3_o2;
MUX2 g1(
.A(i4)
,.B(i3)
,.S(i2)
,.Y(g1_o4)
);
I32 f0(
.A(g1_o4)
,.Y(f0_o2)
);
NAND2 f1(
.A(g1_o4)
,.B(i1)
,.Y(f1_o3)
);
I09 f2(
.A(g1_o4)
,.Y(f2_o2)
);
I32 f3(
.A(g1_o4)
,.Y(f3_o2)
);
assign n1_q = f0_o2;
assign n2_q = f1_o3;
assign n3_q = f2_o2;
assign n4_q = f3_o2;
assign n0_q = g1_o4;
endmodule
