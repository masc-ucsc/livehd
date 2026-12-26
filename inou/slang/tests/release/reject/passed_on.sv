// The input is ordinary to the child, so its release would get lost on the way to `y`.
// :code: unsupported-release-form
// :message: a released bit can reach the output 'y' through a form that hides it
module child(input a, e, output y);
  assign y = e ? a : 1'bz;
endmodule
module passed_on(input a, e, f, output y);
  wire n = e ? a : 1'bz;
  child u(n, f, y);
endmodule
