// Reference mapping for 11_both_buf_fa_nand2.prp in lhdfake2n base cells (revmap search seed 1779).
// Reference: area 0.298368, delay 123.14 ps.
// BSYN default when generated: area 0.508032, delay 127.67 ps (area*delay^2 x1.83).
module top(
   input i0
  ,input i1
  ,input i2
  ,input i3
  ,input i4
  ,output n2_q
  ,output n3_q
  ,output n4_q
  ,output n5_q
  ,output n6_q
  ,output n7_q
  ,output n8_q
);
wire g0_o2;
wire g1_o4;
wire g1_o5;
wire f0_o3;
wire f1_o3;
wire f2_o3;
wire f3_o3;
wire f4_o2;
wire f5_o3;
B06 g0(
.A(i3)
,.Y(g0_o2)
);
FA g1(
.A(g0_o2)
,.B(i1)
,.C(i2)
,.CO(g1_o4)
,.S(g1_o5)
);
NAND2 f0(
.A(g1_o4)
,.B(i4)
,.Y(f0_o3)
);
NAND2 f1(
.A(g1_o4)
,.B(i0)
,.Y(f1_o3)
);
NAND2 f2(
.A(g1_o4)
,.B(i4)
,.Y(f2_o3)
);
NOR2 f3(
.A(g1_o4)
,.B(i4)
,.Y(f3_o3)
);
I09 f4(
.A(g1_o4)
,.Y(f4_o2)
);
NOR2 f5(
.A(g1_o4)
,.B(i3)
,.Y(f5_o3)
);
assign n2_q = g1_o5;
assign n3_q = f0_o3;
assign n4_q = f1_o3;
assign n5_q = f2_o3;
assign n6_q = f3_o3;
assign n7_q = f4_o2;
assign n8_q = f5_o3;
endmodule
