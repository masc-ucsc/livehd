// Reference mapping for 13_both_ha_inv_aoi21.prp in lhdfake2n base cells (revmap search seed 2222).
// Reference: area 0.137088, delay 91.13 ps.
// BSYN default when generated: area 0.193536, delay 97.13 ps (area*delay^2 x1.60).
module top(
   input i0
  ,input i1
  ,input i2
  ,input i4
  ,output n0_q
  ,output n1_q
  ,output n3_q
  ,output n4_q
  ,output n2_q
);
wire bs1_0_o3;
wire bs1_0_o4;
wire bs1_1_o2;
wire bs1_2_o4;
wire g3_AND3_o4;
HA bs1_0(
.A(i4)
,.B(i1)
,.S(bs1_0_o3)
,.CO(bs1_0_o4)
);
I32 bs1_1(
.A(i2)
,.Y(bs1_1_o2)
);
AOI21 bs1_2(
.A(bs1_0_o4)
,.B(i0)
,.C(bs1_1_o2)
,.Y(bs1_2_o4)
);
AND3 g3_AND3(
.A(i2)
,.B(i0)
,.C(bs1_0_o4)
,.Y(g3_AND3_o4)
);
assign n0_q = bs1_0_o3;
assign n1_q = bs1_0_o4;
assign n3_q = bs1_2_o4;
assign n4_q = g3_AND3_o4;
assign n2_q = g3_AND3_o4;
endmodule
