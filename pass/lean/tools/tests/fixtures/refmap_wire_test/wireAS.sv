// The wire toy's spec of the producer: one channel `put`, always allowed, presenting the count k
// (lo) and 0 (hi); each event adds 1 modulo 8.
module wireAS(input clk, output ok, output [2:0] lo, output hi);
  reg [2:0] k;
  always @(posedge clk) k <= k + 3'd1;
  assign ok = 1'b1;
  assign lo = k;
  assign hi = 1'b0;
endmodule
