// What the printed modules of release_pair.prp must do, with every bit compared as 0, 1 or z.
module outs_ref(input [7:0] a, b, input oe, en, input [1:0] sel, input [99:0] d,
                output [7:0] q, p, output [99:0] w, output signed [4:0] s, output [7:0] m, q__drive, q_cgen1);
  assign q = oe ? a : 8'bz;
  assign p[5:0] = a[5:0] ^ 6'h1a;
  assign p[7:6] = oe ? a[7:6] ^ 2'b01 : 2'bz;
  assign w[31:0] = (sel == 1 || sel == 2) ? d[31:0] : 32'bz;
  assign w[99:32] = sel == 2 ? d[99:32] : 68'bz;
  assign s = sel == 3 ? -5'sd3 : 5'bz;
  assign m[3:0] = oe ? a[3:0] | b[3:0] : 4'bz;
  assign m[7:4] = (oe && en) ? a[7:4] | b[7:4] : 4'bz;
  assign q__drive = a & b;
  assign q_cgen1 = b;
endmodule

module pads_ref(input [3:0] a, b, input en, output [3:0] y, k, inout [3:0] io, output [3:0] r, v);
  genvar i;
  generate for (i = 0; i < 4; i = i + 1) begin : g
    assign k[i] = a[i] !== 1'bz;
    assign y[i] = k[i] ? a[i] : b[i];
  end endgenerate
  assign io = en ? b : 4'bz;
  assign r = io;
  assign v = {4{!en}};
endmodule

module copies_ref(input [3:0] a, output [3:0] y, k);
  genvar i;
  generate for (i = 0; i < 4; i = i + 1) begin : g
    assign k[i] = a[i] !== 1'bz;
    assign y[i] = k[i] ? a[i] : 1'bx;
  end endgenerate
endmodule

module hier_ref(input [3:0] a, input en, output [3:0] y, bus);
  assign y = en ? a : 4'b0;
  assign bus = en ? a : 4'bz;
endmodule

module tb;
  reg [7:0] a, b;
  reg oe, en;
  reg [1:0] sel;
  reg [99:0] d;
  wire [7:0] q, p, m, q__drive, q_cgen1, rq, rp, rm, rq__drive, rq_cgen1;
  wire [99:0] w, rw;
  wire signed [4:0] s, rs;
  outs     u0(.a(a), .b(b), .oe(oe), .en(en), .sel(sel), .d(d), .q(q), .p(p), .w(w), .s(s), .m(m), .q__drive(q__drive), .q_cgen1(q_cgen1));
  outs_ref r0(.a(a), .b(b), .oe(oe), .en(en), .sel(sel), .d(d), .q(rq), .p(rp), .w(rw), .s(rs), .m(rm), .q__drive(rq__drive), .q_cgen1(rq_cgen1));

  reg [3:0] az, ez;  // the input, and which of its bits float
  wire [3:0] pa, io, rio, y, k, r, v, ry, rk, rr, rv, hy, hbus, rhy, rhbus, cy, ck, rcy, rck;
  genvar i;
  generate for (i = 0; i < 4; i = i + 1) begin : g
    assign pa[i] = ez[i] ? 1'bz : az[i];
    // The outside drives the pin while the module releases it.
    assign io[i] = en || ez[i] ? 1'bz : a[i];
    assign rio[i] = en || ez[i] ? 1'bz : a[i];
  end endgenerate
  pads     u1(.a(pa), .b(b[3:0]), .en(en), .y(y), .k(k), .io(io), .r(r), .v(v));
  pads_ref r1(.a(pa), .b(b[3:0]), .en(en), .y(ry), .k(rk), .io(rio), .r(rr), .v(rv));
  copies     u3(.a(pa), .y(cy), .k(ck));
  copies_ref r3(.a(pa), .y(rcy), .k(rck));
  hier     u2(.a(a[3:0]), .en(en), .y(hy), .bus(hbus));
  hier_ref r2(.a(a[3:0]), .en(en), .y(rhy), .bus(rhbus));

  integer n;
  initial begin
    for (n = 0; n < 2000; n = n + 1) begin
      a = $random; b = $random; oe = $random; en = $random; sel = $random; d = {$random, $random, $random, $random};
      az = $random; ez = $random;
      #1;
      if ({q, p, w, s, m, q__drive, q_cgen1} !== {rq, rp, rw, rs, rm, rq__drive, rq_cgen1})
        $fatal(1, "outs %0d: %b %b %b %b %b, expected %b %b %b %b %b", n, q, p, w, s, m, rq, rp, rw, rs, rm);
      if ({y, k, io, r, v} !== {ry, rk, rio, rr, rv})
        $fatal(1, "pads %0d: %b %b %b %b %b, expected %b %b %b %b %b", n, y, k, io, r, v, ry, rk, rio, rr, rv);
      if ({cy, ck} !== {rcy, rck}) $fatal(1, "copies %0d: %b %b, expected %b %b", n, cy, ck, rcy, rck);
      if ({hy, hbus} !== {rhy, rhbus}) $fatal(1, "hier %0d: %b %b, expected %b %b", n, hy, hbus, rhy, rhbus);
    end
    $display("release pairs match");
    $finish;
  end
endmodule
