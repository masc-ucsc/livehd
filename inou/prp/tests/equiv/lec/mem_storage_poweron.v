/*
:lec_top: top
:lec_set: formal.engine=bmc formal.simfail=false
A memory's initializer is its reset value AND its power-on contents. cgen
writes a small memory inline as one packed register with both an `initial`
block and the reset arm; read back, that register is ONE flop whose `initial`
sits beside its reset pin, which the flop rule reads as a reset value only. The
reference memory, though, starts at its initializer. With a reset the prologue
cannot force (here `scan` keeps it off), the two used to start from different
contents: the reference at its initializer, the implementation free. The
storage flop of the memory now takes the memory rule.
*/
module top(input clk, input rst_a, input scan, input we, input [1:0] wa, input [7:0] wd, input [1:0] ra,
           output [7:0] rd, output [31:0] all);
  reg [7:0] m [0:3];
  integer k;
  wire rst_n = scan ? 1'b1 : rst_a;
  always @(posedge clk or negedge rst_n)
    if (!rst_n) begin
      for (k = 0; k < 4; k = k + 1) m[k] <= 8'h5a;
    end else if (we) m[wa] <= wd;
  assign rd  = m[ra];
  assign all = {m[3], m[2], m[1], m[0]};
endmodule
