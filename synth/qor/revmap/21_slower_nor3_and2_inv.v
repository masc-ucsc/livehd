// Reference mapping for 21_slower_nor3_and2_inv.prp in lhdfake2n base cells (revmap search seed 2107).
// Reference: area 0.233856, delay 29.48 ps.
// BSYN default when generated: area 0.233856, delay 31.83 ps (area*delay^2 x1.17).
module top(
   input i0
  ,input i1
  ,input i2
  ,output n2_q
  ,output n3_q
  ,output n4_q
  ,output n1_q
);
wire g0_NOR3_o4;
wire g1_AND2_o3;
wire g2_I09_o2;
wire g3_AND3_o4;
wire g5_XOR3_o4;
wire bs0_0_o4;
wire bs0_1_o3;
NOR3 g0_NOR3(
.A(i2)
,.B(i0)
,.C(i1)
,.Y(g0_NOR3_o4)
);
AND2 g1_AND2(
.A(i0)
,.B(i1)
,.Y(g1_AND2_o3)
);
I09 g2_I09(
.A(g1_AND2_o3)
,.Y(g2_I09_o2)
);
AND3 g3_AND3(
.A(i2)
,.B(i0)
,.C(i1)
,.Y(g3_AND3_o4)
);
XOR3 g5_XOR3(
.A(i2)
,.B(i0)
,.C(i1)
,.Y(g5_XOR3_o4)
);
AND3 bs0_0(
.A(i2)
,.B(i0)
,.C(i1)
,.Y(bs0_0_o4)
);
NOR2 bs0_1(
.A(g0_NOR3_o4)
,.B(bs0_0_o4)
,.Y(bs0_1_o3)
);
assign n2_q = bs0_1_o3;
assign n3_q = g3_AND3_o4;
assign n4_q = g2_I09_o2;
assign n1_q = g5_XOR3_o4;
endmodule
