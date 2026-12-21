// Reference mapping for 10_both_and4_nand2_and2.prp in lhdfake2n base cells (revmap search seed 1959).
// Reference: area 0.129024, delay 40.14 ps.
// BSYN default when generated: area 0.177408, delay 46.58 ps (area*delay^2 x1.85).
module top(
   input i0
  ,input i2
  ,input i3
  ,input i5
  ,input i6
  ,input i7
  ,input i8
  ,output n0_q
  ,output n1_q
  ,output n2_q
);
wire g0_AND4_o5;
wire bs0_3_o3;
wire bs1_0_o3;
wire bs1_1_o2;
AND4 g0_AND4(
.A(i7)
,.B(i6)
,.C(i5)
,.D(i0)
,.Y(g0_AND4_o5)
);
NAND2 bs0_3(
.A(i3)
,.B(i2)
,.Y(bs0_3_o3)
);
AND2 bs1_0(
.A(i6)
,.B(i8)
,.Y(bs1_0_o3)
);
I09 bs1_1(
.A(bs1_0_o3)
,.Y(bs1_1_o2)
);
assign n0_q = g0_AND4_o5;
assign n1_q = bs0_3_o3;
assign n2_q = bs1_1_o2;
endmodule
