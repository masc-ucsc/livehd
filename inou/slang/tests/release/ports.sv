// Released bits across module ports: outputs with a companion, tested inputs, open inputs and pulled inputs.

module drv #(parameter W = 2)(input [W-1:0] a, input e, output [W-1:0] q);
  assign q = e ? a : {W{1'bz}};
endmodule

module shared_by_children(input [1:0] a, b, input ea, eb, output [1:0] y);
  drv d0(a, ea, y);
  drv d1(.q(y), .a(b), .e(eb));
endmodule

// A child output and an assign write the same net, in overlapping slices.
module child_and_assign(input [1:0] a, b, input ea, eb, output [3:0] n, output [1:0] y);
  drv d0(a, ea, n[1:0]);
  drv d1(b, eb, n[2:1]);
  drv d2(b, ea, {n[3], n[0]});
  assign n[2] = ~ea ? a[0] : 1'bz;
  assign y = n[2:1];
endmodule

module level1(input a, e, output q);
  assign q = e ? a : 1'bz;
endmodule
module level2(input [1:0] a, e, output q);
  level1 u(a[0], e[0], q);
  level1 v(a[1], e[1], q);
endmodule
module two_levels(input [2:0] a, e, output y);
  level2 u(a[1:0], e[1:0], y);
  level1 v(a[2], e[2], y);
endmodule

module wide_halves(input [1:0] a, input [1:0] e, output [3:0] q);
  drv l(a, e[0], q[1:0]);
  drv h(~a, e[1], q[3:2]);
endmodule
module halves(input [1:0] a, b, input [1:0] ea, eb, output [3:0] y);
  wide_halves u(a, ea, y);
  wide_halves v(b, eb, y);
endmodule

// Only the low bits of the child output can release.
module partly(input [3:0] a, input e, output [3:0] q);
  assign q[1:0] = e ? a[1:0] : 2'bz;
  assign q[3:2] = a[3:2];
endmodule
module partly_released(input [3:0] a, input [1:0] b, input e, f, output [3:0] y, output [3:0] z);
  partly u(a, e, y);
  assign y[1:0] = f ? b : 2'bz;
  partly v(a, f, z);
endmodule

module instance_array(input [2:0] a, e, output y, output [2:0] z);
  level1 u[2:0](a, e, y);
  level1 v[2:0](a, e, z);
endmodule

module widths(input [4:0] a, input e, f, output [4:0] y);
  drv #(.W(5)) u(a, e, y);
  drv #(.W(3)) v(a[4:2], f, y[2:0]);
endmodule

// FPGA style: an input nobody connects selects the default.
module cell_defaults(input [1:0] d, input ce, output [1:0] q);
  assign q = (ce === 1'bz) ? ~d : (d === 2'bzz) ? 2'b10 : ce ? d : 2'b00;
endmodule
module open_inputs(input [1:0] a, input e, output [1:0] w, x, y, z);
  wire [1:0] n = e ? ~a : 2'bz;
  cell_defaults c0(.d(~a), .q(w));
  cell_defaults c1(.d(), .ce(~e), .q(x));
  cell_defaults c2(.d(n), .ce(1'b1), .q(y));
  cell_defaults c3(.d(~a), .ce(~e), .q(z));
endmodule

// The child tests single bits, and a parent releases some of them.
module leaf(input [2:0] d, output [2:0] q);
  assign q = {d[2] !== 1'bz, d[1:0] === 2'b0z, d === 3'b101};
endmodule
module tested_in_child(input [2:0] a, input [1:0] e, output [2:0] y, z);
  wire [2:0] n;
  assign n[1:0] = e[0] ? ~a[1:0] : 2'bz;
  assign n[2] = e[1] ? ~a[2] : 1'bz;
  leaf u(n, y);
  leaf v({~a[2], 1'bz, ~a[0]}, z);
endmodule

module pulled(input tri1 [1:0] a, input tri0 b, input wire c, output [3:0] q);
  pullup (c);
  assign q = {a, b, c};
endmodule
module pulled_inputs(input [1:0] a, input e, output [3:0] y, z, w);
  wire [1:0] n = e ? a : 2'bz;
  wire m = e ? a[0] : 1'bz;
  wire k = e ? a[1] : 1'bz;
  pulled u(n, m, k, y);
  pulled v(.a(), .b(), .c(), .q(z));
  pulled x(a, e, a[1], w);
endmodule

// The parent reads the nets that the ports of its child pull.
module pulled_from_inside(input [1:0] a, input e, f, output [3:0] q, output [2:0] y);
  wire [1:0] n;
  wire m;
  assign n = e ? a : 2'bz;
  assign n[0] = f ? a[1] : 1'bz;
  assign m = f ? a[0] : 1'bz;
  pulled u(n, m, a[0], q);
  assign y = {n, m};
endmodule
