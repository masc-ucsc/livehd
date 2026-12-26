// Net types, pulls, strengths and tri-state primitives.

module wired_and(input [2:0] a, b, ea, eb, output [2:0] y);
  wand [2:0] n;
  genvar i;
  generate for (i = 0; i < 3; i = i + 1) begin
    assign n[i] = ea[i] ? a[i] : 1'bz;
    assign n[i] = eb[i] ? b[i] : 1'bz;
  end endgenerate
  assign y = n;
endmodule

module wired_or(input [2:0] a, b, ea, eb, output [2:0] y);
  trior [2:0] n;
  genvar i;
  generate for (i = 0; i < 3; i = i + 1) begin
    assign n[i] = ea[i] ? a[i] : 1'bz;
    assign n[i] = eb[i] ? b[i] : 1'bz;
  end endgenerate
  assign y = n;
endmodule

module wired_plain(input [2:0] a, b, c, output [2:0] y, z);
  triand [2:0] n;
  assign n = a;
  assign n = b;
  assign n = c;
  wor [2:0] m;
  assign m = a;
  assign m = b;
  assign y = n;
  assign z = m;
endmodule

module pulled_types(input [2:0] a, b, ea, eb, output [2:0] y, z);
  tri0 [2:0] n;
  tri1 [2:0] m;
  genvar i;
  generate for (i = 0; i < 3; i = i + 1) begin
    assign n[i] = ea[i] ? a[i] : 1'bz;
    assign n[i] = eb[i] ? b[i] : 1'bz;
    assign m[i] = ea[i] ? a[i] : 1'bz;
    assign m[i] = eb[i] ? b[i] : 1'bz;
  end endgenerate
  assign y = n;
  assign z = m;
endmodule

module pull_gates(input [1:0] a, input e, output [1:0] y, z, output u, v);
  wire [1:0] n;
  assign n = e ? a : 2'bz;
  pullup p0(n[0]);
  pulldown p1(n[1]);
  assign y = n;
  assign z = e ? a : 2'bz;
  pullup p2(z[1]);
  tri1 t1;
  tri0 t0;
  assign u = t1;
  assign v = t0;
endmodule

module supplies(input a, output x, y, z);
  supply0 gnd;
  supply1 vdd;
  assign x = a & vdd;
  assign y = a | gnd;
  assign z = vdd;
endmodule

module open_drain(input a, b, output y, z);
  assign (strong0, highz1) y = a;
  assign (strong0, highz1) y = b;
  tri1 n;
  assign (strong0, highz1) n = a;
  assign (strong0, highz1) n = b;
  assign z = n;
endmodule

module strengths(input a, b, c, d, output y, z, w);
  assign (weak0, weak1) y = ~d;
  assign (pull0, pull1) y = c ? d : 1'bz;
  assign (strong0, highz1) y = a;
  assign y = b ? a : 1'bz;
  assign (pull0, strong1) z = a;
  assign (strong0, pull1) z = b;
  assign (highz0, strong1) w = a;
  assign (weak0, weak1) w = b;
endmodule

module tristate_gates(input a, e, b, f, output y0, y1, y2, y3, n);
  bufif1 g0(y0, a, e);
  bufif0 g1(y1, a, e);
  notif1 g2(y2, a, e);
  notif0 g3(y3, a, e);
  bufif1 g4(n, a, e);
  notif0 g5(n, b, f);
endmodule

// Enables that decode every value of a select: one writer always drives, so the net is a mux.
module decoded(input [1:0] s, input [3:0] a, b, c, d, output [3:0] y);
  assign y = s == 2 ? c : 4'bz;
  assign y = s == 0 ? a : 4'bz;
  assign y = 2'd3 == s ? d : 4'bz;
  assign y = !(s == 1) ? 4'bz : b;
endmodule

module decoded_loop(input [2:0] s, input [15:0] a, output [1:0] y);
  for (genvar i = 0; i < 8; i++) begin : g
    assign y = (s == i) ? a[2 * i +: 2] : 2'bzz;
  end
endmodule

// One value is missing, and one writer can release: the mask stays.
module decoded_partly(input [1:0] s, input [3:0] a, b, c, input e, output [3:0] y, z);
  assign y = s == 0 ? a : 4'bz;
  assign y = s == 1 ? b : 4'bz;
  assign y = s == 2 ? c : 4'bz;
  wire [3:0] n = e ? a : 4'bz;
  assign z = s[0] == 0 ? n : 4'bz;
  assign z = s[0] == 1 ? b : 4'bz;
endmodule
