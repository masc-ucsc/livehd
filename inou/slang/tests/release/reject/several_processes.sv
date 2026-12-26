// :code: unsupported-shared-net
// :message: several processes assign the variable 'y', and one can release it
module several_processes(input a, b, e, output reg y);
  always @* y = e ? a : 1'bz;
  always @* y = e ? 1'bz : b;
endmodule
