// Reference mapping for 12_both_oai22_xnor3_xnor2.prp in lhdfake2n base cells (revmap search seed 2412).
// Reference: area 0.177408, delay 26.03 ps.
// BSYN default when generated: area 0.201600, delay 32.73 ps (area*delay^2 x1.80).
module top(
   input i1
  ,input i2
  ,input i3
  ,input i4
  ,input i5
  ,output n1_q
  ,output n0_q
);
wire g1_OAI22_o5;
wire bs1_0_o5;
wire bs0_0_o4;
wire bs1_2_o3;
wire bs1_3_o2;
OAI22 g1_OAI22(
.A(i2)
,.B(i3)
,.C(i5)
,.D(i1)
,.Y(g1_OAI22_o5)
);
OAI22 bs1_0(
.A(i2)
,.B(i3)
,.C(i5)
,.D(i1)
,.Y(bs1_0_o5)
);
XNOR3 bs0_0(
.A(i4)
,.B(i5)
,.C(i1)
,.Y(bs0_0_o4)
);
XNOR2 bs1_2(
.A(bs1_0_o5)
,.B(bs0_0_o4)
,.Y(bs1_2_o3)
);
I09 bs1_3(
.A(bs1_2_o3)
,.Y(bs1_3_o2)
);
assign n1_q = bs1_3_o2;
assign n0_q = g1_OAI22_o5;
endmodule
