// :code: overlapping-packed-drivers
// :warning: several writers always drive the same bits of 'n': a bit is unknown where they differ
module always_scalar(input a, b, output y);
  wire n;
  assign n = a;
  assign n = b;
  assign y = n;
endmodule
