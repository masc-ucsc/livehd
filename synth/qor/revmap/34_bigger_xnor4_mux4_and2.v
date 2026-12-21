// Reference mapping for 34_bigger_xnor4_mux4_and2.prp in lhdfake2n base cells (revmap search seed 3025).
// Reference: area 0.451584, delay 104.97 ps.
// BSYN default when generated: area 1.032192, delay 101.73 ps (area*delay^2 x2.15).
module top(
   input i0
  ,input i1
  ,input i2
  ,input i3
  ,input i4
  ,input i5
  ,input i6
  ,output n3_q
  ,output n5_q
  ,output n6_q
  ,output n1_q
);
wire g0_XNOR4_o5;
wire g2_MUX4_o7;
wire bs1_0_o3;
wire bs1_1_o3;
wire bs1_2_o3;
wire bs2_0_o2;
wire bs3_0_o3;
wire bs5_0_o4;
wire bs5_1_o3;
wire bs6_0_o5;
wire bs0_0_o3;
wire bs4_0_o3;
wire xf100_B99_o2;
XNOR4 g0_XNOR4(
.A(i1)
,.B(i4)
,.C(i5)
,.D(i6)
,.Y(g0_XNOR4_o5)
);
MUX4 g2_MUX4(
.A(g0_XNOR4_o5)
,.B(i3)
,.C(i5)
,.D(i1)
,.S(i6)
,.T(i2)
,.Y(g2_MUX4_o7)
);
AND2 bs1_0(
.A(i3)
,.B(i0)
,.Y(bs1_0_o3)
);
AND2 bs1_1(
.A(i6)
,.B(bs1_0_o3)
,.Y(bs1_1_o3)
);
NAND2 bs1_2(
.A(g0_XNOR4_o5)
,.B(bs1_1_o3)
,.Y(bs1_2_o3)
);
I32 bs2_0(
.A(i4)
,.Y(bs2_0_o2)
);
NAND2 bs3_0(
.A(g0_XNOR4_o5)
,.B(bs1_1_o3)
,.Y(bs3_0_o3)
);
MUX2 bs5_0(
.A(i5)
,.B(i1)
,.S(i6)
,.Y(bs5_0_o4)
);
NAND2 bs5_1(
.A(bs5_0_o4)
,.B(i2)
,.Y(bs5_1_o3)
);
XNOR4 bs6_0(
.A(i2)
,.B(bs3_0_o3)
,.C(bs2_0_o2)
,.D(g2_MUX4_o7)
,.Y(bs6_0_o5)
);
NAND2 bs0_0(
.A(bs6_0_o5)
,.B(i6)
,.Y(bs0_0_o3)
);
AND2 bs4_0(
.A(bs6_0_o5)
,.B(i6)
,.Y(bs4_0_o3)
);
B99 xf100_B99(
.A(bs0_0_o3)
,.Y(xf100_B99_o2)
);
assign n3_q = bs5_1_o3;
assign n5_q = bs4_0_o3;
assign n6_q = xf100_B99_o2;
assign n1_q = bs1_2_o3;
endmodule
