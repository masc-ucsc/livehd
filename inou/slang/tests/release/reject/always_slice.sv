// :code: overlapping-packed-drivers
// :warning: several writers always drive the same bits of 'n'
module always_slice(input [3:0] a, b, output [5:0] y);
  wire [5:0] n;
  assign n[3:0] = a;
  assign n[5:2] = b;
  assign y = n;
endmodule
