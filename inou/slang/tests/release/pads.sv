// Bidirectional ports, read as an output pair and an input pair.
// :set: compile.slang.inout_pair=true

module pad(inout p, input o, e, output i, z);
  assign p = e ? o : 1'bz;
  assign i = p;
  assign z = p === 1'bz;
endmodule

module io(inout p, input o, e, output i);
  bufif1 (p, o, e);
  buf (i, p);
endmodule

module wide_io #(parameter W = 2)(inout [W-1:0] p, input [W-1:0] o, input e, output [W-1:0] i);
  assign p = e ? o : {W{1'bz}};
  assign i = p;
endmodule

module drain(inout p, input o, output i);
  assign (strong0, highz1) p = o;
  assign i = p;
endmodule

// `z` of a pad tells a floating wire from an outside 0. `~a` keeps the top inputs out of the tests.
module two_pads_and_writer(input a, b, c, ea, eb, ec, output za, zb, q);
  wire w;
  pad u(w, ~a, ea, , za);
  pad v(.p(w), .o(~b), .e(eb), .z(zb));
  assign w = ec ? ~c : 1'bz;
  assign q = w;
endmodule

module pads_on_pull(input a, b, ea, eb, output ia, ib, q);
  tri1 w;
  io u(w, a, ea, ia);
  io v(w, b, eb, ib);
  assign q = w;
endmodule

module drains_on_pull(input a, b, output ia, ib, q);
  wire w;
  pullup (w);
  drain u(w, a, ia);
  drain v(w, b, ib);
  assign q = w;
endmodule

module pads_on_slices(input [2:0] a, input [1:0] b, input ea, eb, output [2:0] ia, output [1:0] ib, output [3:0] q);
  wire [3:0] w;
  wide_io #(.W(3)) u(w[2:0], a, ea, ia);
  wide_io v({w[3], w[2]}, b, eb, ib);
  assign q = w;
endmodule

module two_pads(inout p, input a, b, ea, eb, output x, y);
  io u(p, a, ea, x);
  io v(.p(p), .o(b), .e(eb), .i(y));
endmodule
module pads_in_child(input a, b, c, ea, eb, ec, output x, y, z);
  wire w;
  two_pads m(w, a, b, ea, eb, x, y);
  io u(w, c, ec, z);
endmodule

// Pins of the top: the outside counts as driving where no writer inside does.
module top_pin(inout p, input o, e, output i);
  assign p = e ? o : 1'bz;
  assign i = p;
endmodule

module two_pads_on_pin(inout p, input a, b, ea, eb, output x, y, q);
  io u(p, a, ea, x);
  io v(p, b, eb, y);
  assign q = p;
endmodule

module drain_pin(inout sda, input o, output i);
  assign sda = o ? 1'bz : 1'b0;
  assign i = sda;
endmodule

module pin_bus(inout [2:0] dq, input [2:0] o, input [1:0] e, output [2:0] i);
  wide_io u(dq[1:0], o[1:0], e[0], i[1:0]);
  io v(dq[2], o[2], e[1], i[2]);
endmodule

module pin_directions(inout r, inout w, inout [1:0] h, input a, e, output i, output [1:0] j);
  assign i = r & a;
  assign w = a;
  assign h[0] = e ? a : 1'bz;
  assign j = h;
endmodule

module pin_registers(input clk, inout [1:0] d, input [1:0] a, input e, output reg [1:0] q);
  reg oe;
  reg [1:0] r;
  always @(posedge clk) begin
    oe <= e;
    r <= a;
    q <= d;
  end
  assign d = oe ? r : 2'bz;
endmodule

// A cell with an inout that only reads takes any input. What reads a pin through a child sees it driven.
module pad_in(inout p, output i);
  assign i = p;
endmodule
module buffer(input a, output y);
  assign y = a;
endmodule
module read_pins(input a, inout p, input o, e, output x, y);
  wire n;
  pad_in u(a, x);
  io v(p, o, e, n);
  buffer w(n, y);
endmodule
