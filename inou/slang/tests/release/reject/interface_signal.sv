// :code: unsupported-release-interface
// :message: the interface signal 'd' can release
interface bus_if;
  logic d;
endinterface
module interface_signal(input a, e, output y);
  bus_if i();
  assign i.d = e ? a : 1'bz;
  assign y = i.d;
endmodule
