// Reference mapping for 32_bigger_buf_nand6_and2.prp in lhdfake2n base cells (revmap search seed 3259).
// Reference: area 0.185472, delay 47.55 ps.
// BSYN default when generated: area 0.314496, delay 46.74 ps (area*delay^2 x1.64).
module top(
   input i0
  ,input i1
  ,input i2
  ,input i3
  ,input i5
  ,output n2_q
  ,output n3_q
  ,output n4_q
  ,output n5_q
);
wire g0_o2;
wire g1_o7;
wire f0_o3;
wire f1_o2;
wire f2_o3;
wire f3_o2;
B17 g0(
.A(i3)
,.Y(g0_o2)
);
NAND6 g1(
.A(i0)
,.B(i1)
,.C(g0_o2)
,.D(i5)
,.E(i2)
,.F(i3)
,.Y(g1_o7)
);
AND2 f0(
.A(g1_o7)
,.B(i3)
,.Y(f0_o3)
);
I09 f1(
.A(g1_o7)
,.Y(f1_o2)
);
NAND2 f2(
.A(g1_o7)
,.B(i2)
,.Y(f2_o3)
);
I09 f3(
.A(g1_o7)
,.Y(f3_o2)
);
assign n2_q = f0_o3;
assign n3_q = f1_o2;
assign n4_q = f2_o3;
assign n5_q = f3_o2;
endmodule
