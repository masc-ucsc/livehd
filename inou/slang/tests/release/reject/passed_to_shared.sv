// The input is ordinary to the child, so the shared net would count its release as a driven bit.
// :code: unsupported-release-form
// :message: a net that can release feeds an input that the instance passes on to another such net
module child(input a, b, e, output y);
  wire t = a;
  assign t = e ? b : 1'bz;
  assign y = ~t;
endmodule
module passed_to_shared(input a, b, e, f, output y);
  wire n = e ? a : 1'bz;
  child u(n, b, f, y);
endmodule
