// :code: unsupported-shared-net
// :message: cannot resolve the writers of 'd': it belongs to an interface
interface bus_if;
  wire [3:0] d;
  modport m(output d);
endinterface
module writer(bus_if.m b, input [3:0] a, input e);
  assign b.d = e ? a : 4'bz;
endmodule
module interface_net(input [3:0] a, b, input ea, eb, output [3:0] y);
  bus_if i();
  writer u(i, a, ea);
  writer v(i, b, eb);
  assign y = i.d;
endmodule
