// :code: unsupported-shared-net
// :message: cannot resolve the writers of 'n': one writer is an output with a pull, a weak writer or a wired net type inside its module
module soft_child(input d, en, output q);
  pullup (q);
  assign q = en ? d : 1'bz;
endmodule
module soft_output(input a, ea, b, eb, output y);
  wire n;
  soft_child u(a, ea, n);
  assign n = eb ? b : 1'bz;
  assign y = n;
endmodule
