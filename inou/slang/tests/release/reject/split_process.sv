// :code: unsupported-release-form
// :message: a process assigns some bits of the variable 'q', which can release, and reads bits that it does not assign
module split_process(input d, en, output y, z);
  logic [1:0] q;
  assign q[1] = en ? ~d : 1'bz;
  always_comb q[0] = q[1] === 1'bz;
  assign y = q[0];
  assign z = q[1];
endmodule
