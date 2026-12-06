// The toy design: counts on the cycles where its environment's `go` is high and holds otherwise (a
// stall). It refines ctrS with one event per `go` cycle and a stutter on every other cycle.
module ctrI(input clk, input go, output [3:0] c_o);
  reg [3:0] c;
  always @(posedge clk) if (go) c <= c + 4'd1;
  assign c_o = c;
endmodule
