// :code: unsupported-trireg
// :message: the trireg net 't' would store a charge
module charge(input a, e, output y);
  trireg t;
  assign t = e ? a : 1'bz;
  assign y = t;
endmodule
