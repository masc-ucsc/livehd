/*
:lec_expect: refuted
MUTATED: the gate latch always enables, so every we writes.
*/
module mem_icg(input clk, input en, input we, input [1:0] wa, input [3:0] wd, input [1:0] ra, output [3:0] o);
  logic en_latch;
  always_latch if (!clk) en_latch <= 1'b1;
  wire gclk = clk & en_latch;
  logic [3:0] mem [4];
  always @(posedge gclk) if (we) mem[wa] <= wd;
  assign o = mem[ra];
endmodule
