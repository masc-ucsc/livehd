// A top input is tested through a child that takes it as driven.
// :code: unsupported-release-form
// :message: a released bit can reach a test for z through a form that hides it
module buffer(input a, output q);
  assign q = a;
endmodule
module tested_through_child(input a, output idle);
  wire n;
  buffer u(a, n);
  assign idle = n === 1'bz;
endmodule
