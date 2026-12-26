// :code: overlapping-packed-drivers
// :warning: several writers always drive the same bits of 'y': a bit is unknown where they differ
module leaf(input [3:0] a, output [3:0] q);
  assign q = ~a;
endmodule
module always_vector(input [3:0] a, b, output [3:0] y);
  leaf u(a, y);
  assign y = b;
endmodule
