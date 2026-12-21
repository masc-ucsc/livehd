// Reference mapping for 16_slower_inv_nor2_and3.prp in lhdfake2n base cells (revmap search seed 1020).
// Reference: area 0.314496, delay 40.97 ps.
// BSYN default when generated: area 0.290304, delay 50.91 ps (area*delay^2 x1.43).
module top(
   input i0
  ,input i1
  ,input i2
  ,output n3_q
  ,output n6_q
  ,output n1_q
);
wire g1_I32_o2;
wire g2_NOR2_o3;
wire g4_AND3_o4;
wire bs0_0_o2;
wire bs0_1_o2;
wire bs0_2_o4;
wire bs0_3_o3;
wire bs1_0_o3;
wire bs1_1_o3;
wire bs1_2_o4;
wire g7_I61_o2;
I32 g1_I32(
.A(i1)
,.Y(g1_I32_o2)
);
NOR2 g2_NOR2(
.A(i0)
,.B(g1_I32_o2)
,.Y(g2_NOR2_o3)
);
AND3 g4_AND3(
.A(i0)
,.B(i1)
,.C(i2)
,.Y(g4_AND3_o4)
);
I32 bs0_0(
.A(i1)
,.Y(bs0_0_o2)
);
I32 bs0_1(
.A(i2)
,.Y(bs0_1_o2)
);
AOI21 bs0_2(
.A(i0)
,.B(bs0_0_o2)
,.C(bs0_1_o2)
,.Y(bs0_2_o4)
);
NOR2 bs0_3(
.A(g2_NOR2_o3)
,.B(bs0_2_o4)
,.Y(bs0_3_o3)
);
XOR2 bs1_0(
.A(i0)
,.B(i2)
,.Y(bs1_0_o3)
);
OR2 bs1_1(
.A(i0)
,.B(i2)
,.Y(bs1_1_o3)
);
MUX2 bs1_2(
.A(bs1_0_o3)
,.B(bs1_1_o3)
,.S(i1)
,.Y(bs1_2_o4)
);
I61 g7_I61(
.A(bs0_3_o3)
,.Y(g7_I61_o2)
);
assign n3_q = g4_AND3_o4;
assign n6_q = bs1_2_o4;
assign n1_q = g7_I61_o2;
endmodule
