// Both clock lanes are the same edge. Packing them at the instance boundary
// must preserve the clock that each register sees.
module clock_lanes(input [1:0] clocks, input d0, d1, output reg q0, q1);
  always @(posedge clocks[0]) q0 <= d0;
  always @(posedge clocks[1]) q1 <= d1;
endmodule

module replicated_clock(input clk, input d0, d1, output q0, q1);
  clock_lanes lanes(.clocks({2{clk}}), .d0(d0), .d1(d1), .q0(q0), .q1(q1));
endmodule
