// The output of the child has no companion, because a net without a writer is an ordinary unknown value there.
// :code: unsupported-release-form
// :message: a released bit can reach a test for z through a form that hides it
module chooses(input e, output q);
  wire p;
  assign q = e ? 1'b0 : p;
endmodule
module open_in_child(input e, output y);
  wire n;
  chooses u(e, n);
  assign y = n === 1'bz;
endmodule
