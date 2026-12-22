// Reference mapping for 41_wide_oai332_xnor2.prp in lhdfake2n base cells.
// Reference: area 0.096768, delay 28.14 ps.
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
wire n1;
wire n0;
OAI332 g0(.A(i0), .B(i1), .C(i2), .D(i3), .E(i4), .F(i5), .G(i6), .H(i7), .Y(n1));
XNOR2 g1(.A(n1), .B(i8), .Y(n0));
assign n0_q = n0;
endmodule
