// The toy spec: a 4-bit counter. One channel, `step`, always allowed (ok), presents the count (c_o);
// each event adds 1.
module ctrS(input clk, output ok, output [3:0] c_o);
  reg [3:0] c;
  always @(posedge clk) c <= c + 4'd1;
  assign ok = 1'b1;
  assign c_o = c;
endmodule
