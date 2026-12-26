// :code: unsupported-shared-net
// :message: cannot resolve the writers of 'n': its writers have different strengths
module wired_strengths(input a, b, output y);
  wand n;
  assign (weak0, weak1) n = a;
  assign n = b;
  assign y = n;
endmodule
