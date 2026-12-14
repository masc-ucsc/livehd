// The mutant of ctrI: on a stall cycle at count 7 it counts anyway. Its refinement check must fail
// (comm: the stutter cycle moves the map).
module ctrM(input clk, input go, output [3:0] c_o);
  reg [3:0] c;
  always @(posedge clk) if (go || c == 4'd7) c <= c + 4'd1;
  assign c_o = c;
endmodule
