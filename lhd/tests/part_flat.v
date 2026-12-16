// Flat top for the pass.color + pass.partition LEC test.
// Several fan-out points + two output cones give the coloring multiple regions,
// so partition produces several modules wired through a new top.
module part_flat(input [15:0] a, input [15:0] b, input [15:0] c, output [15:0] y, output [15:0] z);
  wire [15:0] s = a + b;   // fan-out 2 (feeds the y-cone and the z-cone), and wide enough to be its own synthesis color
  wire [15:0] t = b ^ c;
  assign y = s & t;
  assign z = s ^ c;
endmodule
