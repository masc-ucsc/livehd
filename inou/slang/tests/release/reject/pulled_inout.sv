// :set: compile.slang.inout_pair=true
// :code: unsupported-shared-net
// :message: the strength of a pull or a weak writer does not cross an inout port
module pulled_inout(inout p, input o, e, output i);
  pullup (p);
  assign p = e ? o : 1'bz;
  assign i = p;
endmodule
