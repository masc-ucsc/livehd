// The wire toy's spec of the consumer: a one-place buffer of 4-bit words (lo 3 bits, hi 1 bit).
// Channel `in` (sel 0): allowed when empty, its response words are the word; `out` (sel 1):
// allowed when full, presents the word.
module wireBS(input clk, input sel, input [2:0] lo, input hi, output ok_in, output ok_out,
              output [2:0] wlo_o, output whi_o);
  reg f;
  reg [2:0] wlo;
  reg whi;
  always @(posedge clk) begin
    if (!sel) begin
      f <= 1'b1;
      wlo <= lo;
      whi <= hi;
    end else f <= 1'b0;
  end
  assign ok_in = !f;
  assign ok_out = f;
  assign wlo_o = wlo;
  assign whi_o = whi;
endmodule
