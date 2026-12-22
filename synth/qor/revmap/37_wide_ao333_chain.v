// Reference mapping for 37_wide_ao333_chain.prp in lhdfake2n base cells.
// Reference: area 0.088704, delay 50.14 ps.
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
);
wire n0;
AO333 g0(.A(i0), .B(i1), .C(i2), .D(i3), .E(i4), .F(i5), .G(i6), .H(i7), .I(i8), .Y(n0));
assign n0_q = n0;
endmodule
