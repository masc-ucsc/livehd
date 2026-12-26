// :set: compile.slang.inout_pair=true
// :code: unsupported-inout-port
// :message: the inout port 'p' is not a plain wire
module inout_net_type(inout tri1 p, input o, e, output i);
  assign p = e ? o : 1'bz;
  assign i = p;
endmodule
