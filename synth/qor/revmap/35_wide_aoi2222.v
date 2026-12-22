// Reference mapping for 35_wide_aoi2222.prp in lhdfake2n base cells.
// Reference: area 0.072576, delay 33.14 ps.
module top(
   input i0
  ,input i1
  ,input i2
  ,input i3
  ,input i4
  ,input i5
  ,input i6
  ,input i7
  ,output n0_q
);
wire n0;
AOI2222 g0(.A(i0), .B(i1), .C(i2), .D(i3), .E(i4), .F(i5), .G(i6), .H(i7), .Y(n0));
assign n0_q = n0;
endmodule
