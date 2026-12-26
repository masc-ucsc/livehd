// :code: unsupported-release-form
// :message: a released bit can reach the output 'y' through a form that hides it
module streamed_value(input [3:0] a, input e, output [3:0] y);
  wire n = e ? a[0] : 1'bz;
  assign y = e ? {<<{a[3:1], n}} : 4'bz;
endmodule
