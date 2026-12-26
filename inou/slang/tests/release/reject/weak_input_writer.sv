// :code: unsupported-shared-net
// :message: the input port .d. is also driven inside the module
module weak_child(input d, output q);
  assign (weak0, weak1) d = 1'b0;
  assign q = ~d;
endmodule
module weak_input_writer(input a, ea, output y);
  wire n;
  weak_child u(n, y);
  assign n = ea ? a : 1'bz;
endmodule
