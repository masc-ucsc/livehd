// Reference mapping for 39_wide_ao2222_onehot.prp in lhdfake2n base cells.
// Reference: area 0.120960, delay 53.14 ps.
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
  ,output n1_q
);
wire n0;
wire n1;
AO2222 g0(.A(i0), .B(i1), .C(i2), .D(i3), .E(i4), .F(i5), .G(i6), .H(i7), .Y(n0));
NOR4 g1(.A(i0), .B(i2), .C(i4), .D(i6), .Y(n1));
assign n0_q = n0;
assign n1_q = n1;
endmodule
