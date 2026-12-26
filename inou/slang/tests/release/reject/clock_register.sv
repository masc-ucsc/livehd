// :code: unsupported-release-storage
// :message: the clock or reset 'k' can release
module clock_register(input clk, input a, e, output reg y, output z);
  reg k;
  always @(posedge clk) k <= e ? a : 1'bz;
  always @(posedge k) y <= a;
  assign z = k;
endmodule
