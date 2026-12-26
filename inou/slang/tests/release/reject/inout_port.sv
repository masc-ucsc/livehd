// :code: unsupported-inout-port
// :message: inout
module inout_port(inout p, input o, e, output i);
  assign p = e ? o : 1'bz;
  assign i = p;
endmodule
