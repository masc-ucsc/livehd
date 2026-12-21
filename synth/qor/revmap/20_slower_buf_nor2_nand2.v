// Reference mapping for 20_slower_buf_nor2_nand2.prp in lhdfake2n base cells (revmap search seed 1097).
// Reference: area 0.217728, delay 39.81 ps.
// BSYN default when generated: area 0.137088, delay 54.94 ps (area*delay^2 x1.20).
module top(
   input i0
  ,input i1
  ,input i2
  ,output n1_q
  ,output n2_q
  ,output n3_q
  ,output n4_q
  ,output n5_q
  ,output n6_q
  ,output n7_q
);
wire g1_o2;
wire f0_o3;
wire f1_o3;
wire f2_o2;
wire f3_o3;
wire f4_o2;
wire f5_o2;
wire f6_o2;
B03 g1(
.A(i2)
,.Y(g1_o2)
);
NOR2 f0(
.A(g1_o2)
,.B(i0)
,.Y(f0_o3)
);
NAND2 f1(
.A(g1_o2)
,.B(i2)
,.Y(f1_o3)
);
I61 f2(
.A(g1_o2)
,.Y(f2_o2)
);
NAND2 f3(
.A(g1_o2)
,.B(i1)
,.Y(f3_o3)
);
I09 f4(
.A(g1_o2)
,.Y(f4_o2)
);
I09 f5(
.A(g1_o2)
,.Y(f5_o2)
);
I09 f6(
.A(g1_o2)
,.Y(f6_o2)
);
assign n1_q = f0_o3;
assign n2_q = f1_o3;
assign n3_q = f2_o2;
assign n4_q = f3_o3;
assign n5_q = f4_o2;
assign n6_q = f5_o2;
assign n7_q = f6_o2;
endmodule
