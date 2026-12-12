// synth.fanout.replicate fixture: register `sel` selects four 16-bit muxes (64 loads, past synth.fanout.max 16) and
// adders follow them, so the Q side is deep and the D side (an input) is not.
module fany(input clk, input s, input [15:0] a0, input [15:0] a1, input [15:0] a2, input [15:0] a3,
            output reg [15:0] y0, output reg [15:0] y1, output reg [15:0] y2, output reg [15:0] y3);
  reg sel;
  always @(posedge clk) sel <= s;
  wire [15:0] p0 = sel ? a0 : a1;
  wire [15:0] p1 = sel ? a1 : a2;
  wire [15:0] p2 = sel ? a2 : a3;
  wire [15:0] p3 = sel ? a3 : a0;
  always @(posedge clk) y0 <= (p0 + p1) ^ (p2 - a3);
  always @(posedge clk) y1 <= (p1 + p2) ^ (p3 - a0);
  always @(posedge clk) y2 <= (p2 + p3) ^ (p0 - a1);
  always @(posedge clk) y3 <= (p3 + p0) ^ (p1 - a2);
endmodule
