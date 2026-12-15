/*
:lec_top: mem_icg
A memory written on clk with an enable, against a netlist that gates the
memory clock with a spelled-out latch ICG: And(clk, latch(en) while clk is
low), the shape a mapped netlist reaches LEC with. Variant _1 is that netlist
and must PROVE (the gate enable is the write commit); _2 opens the gate
unconditionally and must REFUTE.
*/
module mem_icg(input clk, input en, input we, input [1:0] wa, input [3:0] wd, input [1:0] ra, output [3:0] o);
  logic [3:0] mem [4];
  always @(posedge clk) if (en && we) mem[wa] <= wd;
  assign o = mem[ra];
endmodule
