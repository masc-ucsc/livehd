// :code: unsupported-shared-net
// :message: the input port 'a' is also driven inside the module
module driven_input(input wire a, input b, output y);
  assign a = b;
  assign y = a;
endmodule
