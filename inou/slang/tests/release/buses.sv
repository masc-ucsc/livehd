// Several conditional writers of one net. buses_ref.prp has the handwritten references.

module pair_ab(input [3:0] a, b, input ea, eb, output [3:0] y);
  wire [3:0] n;
  assign n = ea ? a : 4'bz;
  assign n = eb ? b : 4'bz;
  assign y = n;
endmodule

module pair_ba(input [3:0] a, b, input ea, eb, output [3:0] y);
  assign y = eb ? b : 4'bz;
  assign y = !ea ? 4'bzzzz : a;
endmodule

module complementary(input [3:0] a, b, input s, output [3:0] y);
  tri [3:0] n;
  assign n = s ? a : 'z;
  assign n = s ? 'z : b;
  assign y = n + 4'd1;
endmodule

module per_bit(input [3:0] a, b, ea, eb, output [3:0] y);
  genvar i;
  generate for (i = 0; i < 4; i = i + 1) begin
    assign y[i] = ea[i] ? a[i] : 1'bz;
    assign y[i] = eb[i] ? b[i] : 1'bz;
  end endgenerate
endmodule

module overlapping(input [4:0] a, b, input ea, eb, output [7:0] y);
  wire [7:0] n;
  assign n[4:0] = ea ? a : 5'bz;
  assign n[7:3] = eb ? b : 5'bz;
  assign y = n;
endmodule

module wide(input [69:0] a, b, input ea, eb, output [69:0] y);
  assign y = ea ? a : 70'bz;
  assign y = eb ? b : {70{1'bz}};
endmodule

module generated(input [7:0] a, input [3:0] e, output [1:0] y);
  tri [1:0] n;
  genvar i;
  generate for (i = 0; i < 4; i = i + 1) begin : g
    wire [1:0] t = a[i * 2 +: 2];
    assign n = e[i] ? t : 2'bz;
  end endgenerate
  assign y = n;
endmodule

module initializer(input [1:0] a, b, input ea, eb, output [1:0] y);
  wire [1:0] n = ea ? a : 2'bz;
  assign n = eb ? b : 2'bz;
  assign y = n;
endmodule

// The second bus takes the first one as a writer.
module chained(input [1:0] a, b, input ea, eb, f, g, output [1:0] y, z);
  wire [1:0] p, q;
  assign p = ea ? a : 2'bz;
  assign p = eb ? b : 2'bz;
  assign q = f ? p : 2'bz;
  assign q = g ? b : 2'bz;
  assign y = p;
  assign z = q;
endmodule

module signed_net(input signed [2:0] a, b, input ea, eb, output signed [5:0] y);
  wire signed [2:0] n;
  assign n = ea ? a : 3'bz;
  assign n = eb ? b : 3'bz;
  assign y = n;
endmodule

typedef struct packed {
  logic [1:0] hi;
  logic [1:0] lo;
} pair_t;

module struct_net(input [3:0] a, input [1:0] b, input ea, eb, output [3:0] y);
  wire pair_t n;
  assign n = ea ? a : 4'bz;
  assign n.hi = eb ? b : 2'bz;
  assign y = n;
endmodule

module array_net(input [3:0] a, input [1:0] e, output [3:0] y);
  wire [1:0] n[1:0];
  assign n[0] = e[0] ? a[1:0] : 2'bz;
  assign n[1] = e[1] ? a[3:2] : 2'bz;
  assign n[0] = e[1] ? a[3:2] : 2'bz;
  assign y = {n[1], n[0]};
endmodule

// Procedures write variables, and the net joins them.
module procedures(input [3:0] a, b, input ea, input [1:0] eb, output [3:0] y);
  reg [3:0] r, q;
  always @*
    if (ea) r = a;
    else r = 'z;
  always @* begin
    q = 4'bz;
    if (eb[0]) q[1:0] = b[1:0];
    if (eb[1]) q[3:2] = b[3:2];
  end
  assign y = r;
  assign y = q;
endmodule

// Two writers that never release: a bit is unknown where they differ.
module always_on(input [3:0] a, b, input s, output [3:0] y, output z);
  wire k;
  assign y = a;
  assign y = b;
  assign k = s;
  assign k = 1'b0;
  assign z = k;
endmodule
