// :set: compile.slang.inout_as_driven=true
// :code: unsupported-shared-net
// :message: inout_as_driven does not keep when it releases the net
module pad(inout p, input o, e, output i);
  assign p = e ? o : 1'bz;
  assign i = p;
endmodule
module inout_as_driven(input a, b, ea, eb, output x, y);
  wire w;
  pad u(w, a, ea, x);
  pad v(w, b, eb, y);
endmodule
