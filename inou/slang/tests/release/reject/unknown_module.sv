// Without a definition the direction of a port is unknown.
// :slang: --ignore-unknown-modules
// :code: unsupported-shared-net
// :message: a black box is connected to 'n', which other writers share: it may drive the net too
module unknown_module(input a, b, e, output y);
  wire n;
  somewhere u(.p(n), .a(a));
  assign n = e ? b : 1'bz;
  assign y = n;
endmodule
