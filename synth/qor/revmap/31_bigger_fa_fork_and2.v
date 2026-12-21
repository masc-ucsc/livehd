// Reference mapping for 31_bigger_fa_fork_and2.prp in lhdfake2n base cells (revmap search seed 1585).
// Reference: area 0.201600, delay 78.29 ps.
// BSYN default when generated: area 0.379008, delay 74.02 ps (area*delay^2 x1.68).
module top(
   input i0
  ,input i1
  ,input i2
  ,input i3
  ,input i4
  ,output n1_q
  ,output n2_q
  ,output n4_q
  ,output n5_q
  ,output n6_q
  ,output n3_q
);
wire g0_o4;
wire g0_o5;
wire g1_o2;
wire g1_o3;
wire f0_o3;
wire f1_o3;
wire f2_o3;
FA g0(
.A(i3)
,.B(i1)
,.C(i4)
,.CO(g0_o4)
,.S(g0_o5)
);
FORK g1(
.A(g0_o4)
,.Y(g1_o2)
,.Z(g1_o3)
);
AND2 f0(
.A(g1_o3)
,.B(i3)
,.Y(f0_o3)
);
AND2 f1(
.A(g1_o3)
,.B(i2)
,.Y(f1_o3)
);
NOR2 f2(
.A(g1_o3)
,.B(i0)
,.Y(f2_o3)
);
assign n1_q = g0_o5;
assign n2_q = g1_o2;
assign n4_q = f0_o3;
assign n5_q = f1_o3;
assign n6_q = f2_o3;
assign n3_q = g1_o3;
endmodule
