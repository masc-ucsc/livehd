// :set: compile.slang.inout_pair=true
// :code: unsupported-shared-net
// :message: cannot resolve the writers of 'w': the inout port of an instance does not learn that the net is a wired one
module pad(inout p, input o, e, output i);
  assign p = e ? o : 1'bz;
  assign i = p;
endmodule
module wired_inout(input a, b, ea, eb, output x, y);
  wand w;
  pad u(w, a, ea, x);
  pad v(w, b, eb, y);
endmodule
