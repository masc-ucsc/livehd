// Known outputs of shared nets under `lhd sim`: known_tb.prp reads an output only where Verilog gives a 0 or a 1.

// The reproducer, in both writer orders.
module order_ab(input a, b, ea, eb, output q);
  assign q = ea ? a : 1'bz;
  assign q = eb ? b : 1'bz;
endmodule

module order_ba(input a, b, ea, eb, output q);
  assign q = eb ? b : 1'bz;
  assign q = ea ? a : 1'bz;
endmodule

module drv(input [1:0] a, input e, output [1:0] q);
  assign q = e ? a : 2'bz;
endmodule

// Four children on one bus, one of them selected.
module decoded(input [7:0] a, input [1:0] s, output [1:0] q);
  wire [1:0] n;
  genvar i;
  generate for (i = 0; i < 4; i = i + 1) begin : g
    drv d(a[i * 2 +: 2], s == i, n);
  end endgenerate
  assign q = n;
endmodule

module pulls(input a, b, ea, eb, output up, down, all, any);
  tri1 u;
  tri0 d;
  wand w;
  wor r;
  assign u = ea ? a : 1'bz;
  assign d = eb ? b : 1'bz;
  assign w = a;
  assign w = b;
  assign r = a;
  assign r = b;
  assign up = u;
  assign down = d;
  assign all = w;
  assign any = r;
endmodule

module tests(input a, b, ea, eb, output idle, zero, output reg [1:0] pick);
  wire n;
  assign n = ea ? ~a : 1'bz;
  assign n = eb ? ~b : 1'bz;
  assign idle = n === 1'bz;
  assign zero = n === 1'b0;
  always @*
    casez (n)
      1'b1: pick = 1;
      default: pick = 2;
    endcase
endmodule

module registered(input clk, input [1:0] a, b, input s, output [1:0] q);
  reg [1:0] r;
  reg k;
  always @(posedge clk) begin
    r <= s ? a : 2'bz;
    k <= s;
  end
  assign q = r;
  assign q = k ? 2'bz : b;
endmodule
