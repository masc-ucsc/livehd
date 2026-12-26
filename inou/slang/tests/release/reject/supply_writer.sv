// :code: unsupported-shared-net
// :message: the supply net 'gnd' has a writer
module supply_writer(input a, output y);
  supply0 gnd;
  assign gnd = a;
  assign y = gnd;
endmodule
