// How a released bit moves through expressions, functions and procedures.
// :not_icarus: patterns

module parameters(input [3:0] a, input e, f, output [3:0] y, z);
  parameter [3:0] P = 4'b1zz0;
  localparam Q = {2{2'b?1}};
  assign y = e ? P : Q;
  assign z = f ? a : P;
endmodule

module aliases(input [3:0] a, input e, output [3:0] y);
  wire [3:0] n, m, k;
  assign n = e ? a : 4'bz;
  assign m = n;
  assign k = m;
  assign y = k;
endmodule

module concatenations(input [5:0] a, input e, f, output [3:0] y, output [1:0] z, output [4:0] w, output [3:0] r);
  wire n = f ? a[0] : 1'bz;
  assign {y, z} = e ? a : 6'bz;
  assign w = {n, a[1], 2'bzz, n};
  assign r = {2{n, 1'b1}};
endmodule

module patterns(input [3:0] a, input e, f, output [3:0] y, z);
  typedef struct packed {
    logic [1:0] hi;
    logic [1:0] lo;
  } pair_t;
  pair_t p;
  logic [1:0][1:0] v;
  assign p = e ? '{hi: a[3:2], lo: 2'bz} : '{hi: 2'bz, lo: a[1:0]};
  assign v = f ? '{a[1:0], a[3:2]} : '{default: 'z};
  assign y = p;
  assign z = v;
endmodule

module functions(input [3:0] a, b, input ea, eb, output [3:0] y);
  function [3:0] selected(input [3:0] v, input on);
    selected = on ? v : 4'bz;
  endfunction
  function automatic [3:0] assigned(input [3:0] v, input on);
    reg [3:0] t;
    t = 4'bz;
    if (on) t = v;
    return t;
  endfunction
  assign y = selected(a, ea);
  assign y = assigned(b, eb);
endmodule

module branches(input [3:0] a, b, input e, input [1:0] f, output reg [3:0] y);
  always @* begin
    y = 4'bz;
    if (e) y = a;
    if (f[0]) y[1:0] = b[1:0];
    else if (f[1]) y[3] = 1'bz;
  end
endmodule

module cases(input [3:0] a, b, input [1:0] s, output reg [3:0] y);
  always @*
    case (s)
      0: y = a;
      1: y = b;
      2: y = {2'bz, a[1:0]};
      default: y = 'z;
    endcase
endmodule

module loops(input [3:0] a, e, output reg [3:0] y);
  integer i;
  always @*
    for (i = 0; i < 4; i = i + 1)
      if (e[i]) y[i] = a[i];
      else y[i] = 1'bz;
endmodule

module conversions(input signed [2:0] a, input [2:0] e, output signed [5:0] y, output [1:0] t, output [2:0] b);
  wire signed [2:0] n;
  bit [2:0] two_state;
  genvar i;
  generate for (i = 0; i < 3; i = i + 1) assign n[i] = e[i] ? a[i] : 1'bz;
  endgenerate
  assign y = n;
  assign t = n;
  always_comb two_state = n;
  assign b = two_state;
endmodule

module selects(input [7:0] a, input [2:0] i, input [1:0] e, output y, output [1:0] z, output reg [7:0] w);
  wire [7:0] n;
  assign n[3:0] = e[0] ? a[3:0] : 4'bz;
  assign n[7:4] = e[1] ? a[7:4] : 4'bz;
  assign y = n[i];
  assign z = n[i[1:0] * 2 +: 2];
  always @* begin
    w = 'z;
    if (e[0]) w[i] = a[i];
  end
endmodule

// Any other operator drives its result and reads a released bit as unknown.
module operators(input [3:0] a, b, input e, output [3:0] y, z, w, output v);
  wire [3:0] n = e ? a : 4'bz;
  assign y = n & b;
  assign z = n | b;
  assign w = n + b;
  assign v = ^(n ^ b);
endmodule
