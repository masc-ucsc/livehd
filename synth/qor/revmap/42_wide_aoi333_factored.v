// Reference mapping for 42_wide_aoi333_factored.prp in lhdfake2n base cells.
// Reference: area 0.080640, delay 44.13 ps.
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
AOI333 g0(.A(i0), .B(i1), .C(i2), .D(i0), .E(i3), .F(i4), .G(i5), .H(i6), .I(i7), .Y(n0));
assign n0_q = n0;
endmodule
