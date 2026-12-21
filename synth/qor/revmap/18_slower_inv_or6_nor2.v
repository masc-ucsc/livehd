// Reference mapping for 18_slower_inv_or6_nor2.prp in lhdfake2n base cells (revmap search seed 1021).
// Reference: area 0.266112, delay 41.69 ps.
// BSYN default when generated: area 0.241920, delay 48.50 ps (area*delay^2 x1.23).
module top(
   input i0
  ,input i2
  ,input i3
  ,input i4
  ,input i5
  ,input i6
  ,output n1_q
  ,output n2_q
  ,output n3_q
  ,output n4_q
  ,output n5_q
  ,output n6_q
  ,output n7_q
  ,output n0_q
);
wire g0_o2;
wire g1_o7;
wire g2_o3;
wire g3_o2;
wire f0_o3;
wire f1_o2;
wire f2_o3;
wire f3_o2;
I09 g0(
.A(i2)
,.Y(g0_o2)
);
OR6 g1(
.A(i5)
,.B(i6)
,.C(i4)
,.D(i2)
,.E(i0)
,.F(i3)
,.Y(g1_o7)
);
NOR2 g2(
.A(i5)
,.B(g0_o2)
,.Y(g2_o3)
);
I61 g3(
.A(i0)
,.Y(g3_o2)
);
NOR2 f0(
.A(g0_o2)
,.B(i3)
,.Y(f0_o3)
);
I61 f1(
.A(g0_o2)
,.Y(f1_o2)
);
NAND2 f2(
.A(g0_o2)
,.B(i0)
,.Y(f2_o3)
);
I09 f3(
.A(g0_o2)
,.Y(f3_o2)
);
assign n1_q = g1_o7;
assign n2_q = g2_o3;
assign n3_q = g3_o2;
assign n4_q = f0_o3;
assign n5_q = f1_o2;
assign n6_q = f2_o3;
assign n7_q = f3_o2;
assign n0_q = g0_o2;
endmodule
