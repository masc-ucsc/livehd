// A memory whose readers look at one byte of every word.
module sweep_mem(input clk, input wa, input [15:0] wd, input we, input ra, output [7:0] q);
  reg [15:0] mem [0:1];
  always @(posedge clk) if (we) mem[wa] <= wd;
  assign q = mem[ra][15:8];
endmodule

// Half of the words are never written, and bits 2 to 5 of the others only ever get what the reset puts there. What is left of a
// word is two pieces.
module reset_mem(input clk, input rst, input we, input [1:0] wa, input [5:0] wd, input [2:0] ra, output [9:0] q);
  reg [9:0] mem [0:7];
  integer i;
  always @(posedge clk)
    if (rst) for (i = 0; i < 8; i = i + 1) mem[i] <= 10'b10_1001_1101;
    else if (we) mem[{1'b0, wa}] <= {wd[5:2], 4'b0111, wd[1:0]};
  assign q = mem[ra];
endmodule
