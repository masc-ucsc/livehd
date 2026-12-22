// Reference mapping for 38_wide_aoi332_nand2.prp in lhdfake2n base cells.
// Reference: area 0.096768, delay 39.82 ps.
module top(
   input i0
  ,input i1
  ,input i2
  ,input i3
  ,input i4
  ,input i5
  ,input i6
  ,input i7
  ,input i8
  ,output n0_q
  ,output n1_q
);
wire n1;
wire n0;
NAND2 g0(.A(i0), .B(i8), .Y(n1));
AOI332 g1(.A(n1), .B(i1), .C(i2), .D(i3), .E(i4), .F(i5), .G(i6), .H(i7), .Y(n0));
assign n0_q = n0;
assign n1_q = n1;
endmodule
