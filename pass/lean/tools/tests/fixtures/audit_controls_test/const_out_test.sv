// audit_controls_test: every output is an input or a constant, so the certificate has sources and
// no nodes (a valid certificate, which the static gates must accept)
module const_out_test(input [7:0] a, output [7:0] y, output [3:0] k);
  assign y = a;
  assign k = 4'd5;
endmodule
