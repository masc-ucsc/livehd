// Crossing-net share fixture: with synth.stop_cmp/stop_arith the compare and each adder are their own colors, and
// `en` (the compare's output) is the carry-in of four adders, so four regions read one net.
module fanw(input clk, input [15:0] a0, input [15:0] a1, input [15:0] a2, input [15:0] a3, input [15:0] b,
            output reg [15:0] y0, output reg [15:0] y1, output reg [15:0] y2, output reg [15:0] y3);
  wire en = (a0 ^ a1) < (a2 ^ a3);
  always @(posedge clk) y0 <= a0 + b + en;
  always @(posedge clk) y1 <= a1 + b + en;
  always @(posedge clk) y2 <= a2 + b + en;
  always @(posedge clk) y3 <= a3 + b + en;
endmodule
