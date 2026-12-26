// :code: unsupported-release-form
// :message: a released bit of 'n' is selected by the net itself
module self_select(input [3:0] a, input e, output y);
  wire [3:0] n = e ? a : 4'bz;
  assign y = n[n[1:0]];
endmodule
