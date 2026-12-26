// The output of the child has no companion, because the release comes from the parent.
// :code: unsupported-release-form
// :message: a released bit can reach the output 'y' through a form that hides it
module child(input a, output y);
  assign y = a;
endmodule
module passed_through(input a, e, output y);
  wire n = e ? a : 1'bz;
  child u(n, y);
endmodule
