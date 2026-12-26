// Memories on a shared net. A simulator keeps a z in a memory, which no hardware does.
// :not_icarus: mem_bus
// :not_icarus: mem_read
// :not_icarus: mem_loop

// A memory stores a released bit as unknown and always drives what it reads.
module mem_bus(input clk, input we, oe, input [1:0] i, input [3:0] a, input e, output [3:0] y);
  reg [3:0] m[0:3];
  wire [3:0] n;
  assign n = e ? a : 4'bz;
  assign n = oe ? m[i] : 4'bz;
  always @(posedge clk) if (we) m[i] <= n;
  assign y = n;
endmodule

module mem_read(input clk, input we, input [1:0] i, input [3:0] a, input e, output [3:0] y);
  reg [3:0] m[0:3];
  always @(posedge clk) if (we) m[i] <= e ? a : 4'bz;
  assign y = m[i];
endmodule

// The released word goes through the memory of a child and back to the net.
module mem_child(input clk, input we, oe, input [1:0] i, input [3:0] d, output [3:0] q);
  reg [3:0] m[0:3];
  always @(posedge clk) if (we) m[i] <= d;
  assign q = oe ? m[i] : 4'bz;
endmodule

module mem_loop(input clk, input we, oe, s, input [1:0] i, input [3:0] a, output reg [3:0] y);
  wire [3:0] n;
  mem_child u(clk, we, oe, i, s ? a : n, n);
  always @(posedge clk) y <= n & {4{oe}};
endmodule
