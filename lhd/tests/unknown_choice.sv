// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// Nets with several writers whose undriven and contended bits are x, written as the logic the reader makes of them:
// `one` is high where a writer drives a 1, `zero` where one drives a 0, and the net is `one ^ (unknown & 'x)`.
module two_writers #(
    parameter int W = 8
) (
    input  logic [W-1:0] a,
    input  logic [W-1:0] b,
    input  logic         ea,
    input  logic         eb,
    output logic [W-1:0] y
);
  wire [W-1:0] one = (ea ? a : '0) | (eb ? b : '0);
  wire [W-1:0] zero = (ea ? ~a : '0) | (eb ? ~b : '0);
  wire [W-1:0] unknown = ~(one ^ zero);
  assign y = one ^ (unknown & {W{1'bx}});
endmodule

module unknown_choice (
    input  logic              clk,
    input  logic        [7:0] a,
    input  logic        [7:0] b,
    input  logic        [7:0] c,
    input  logic        [7:0] d,
    input  logic        [7:0] ma,
    input  logic        [7:0] mb,
    input  logic        [7:0] mc,
    input  logic        [7:0] md,
    input  logic              ea,
    input  logic              eb,
    input  logic              ec,
    input  logic              ed,
    output logic        [7:0] alone,
    output logic        [7:0] masked,
    output logic        [7:0] masks,
    output logic              bit_net,
    output logic signed [7:0] signed_net,
    output logic        [9:0] signed_sum,
    output logic        [7:0] four,
    output logic        [7:0] four_masks,
    output logic        [7:0] pulled,
    output logic        [7:0] slices,
    output logic        [3:0] middle,
    output logic        [7:0] same,
    output logic        [7:0] flipped,
    output logic        [7:0] state,
    output logic       [71:0] wide,
    output logic        [7:0] other
);
  // One writer.
  wire [7:0] alone1 = ea ? a : '0, alone0 = ea ? ~a : '0;
  assign alone = alone1 ^ (~(alone1 ^ alone0) & 8'bx);
  wire [7:0] masked1 = ma & a, masked0 = ma & ~a;
  assign masked = masked1 ^ (~(masked1 ^ masked0) & 8'bx);

  // Two: an enable per bit, one bit, signed.
  wire [7:0] masks1 = (ma & a) | (mb & b), masks0 = (ma & ~a) | (mb & ~b);
  assign masks = masks1 ^ (~(masks1 ^ masks0) & 8'bx);
  two_writers #(.W(1)) u_bit (.a(a[0]), .b(b[0]), .ea, .eb, .y(bit_net));
  wire [7:0] signed1 = (ea ? c : '0) | (eb ? d : '0), signed0 = (ea ? ~c : '0) | (eb ? ~d : '0);
  wire signed [7:0] signed_value = signed1 ^ (~(signed1 ^ signed0) & 8'bx);
  assign signed_net = signed_value;
  assign signed_sum = signed_value + 10'sd3;

  // Four.
  wire [7:0] four1 = (ea ? a : '0) | (eb ? b : '0) | (ec ? c : '0) | (ed ? d : '0);
  wire [7:0] four0 = (ea ? ~a : '0) | (eb ? ~b : '0) | (ec ? ~c : '0) | (ed ? ~d : '0);
  assign four = four1 ^ (~(four1 ^ four0) & 8'bx);
  wire [7:0] mask1 = (ma & a) | (mb & b) | (mc & c) | (md & d), mask0 = (ma & ~a) | (mb & ~b) | (mc & ~c) | (md & ~d);
  assign four_masks = mask1 ^ (~(mask1 ^ mask0) & 8'bx);

  // A pull gives the undriven net a value: only a conflict is x.
  assign pulled = (four1 | ~({8{ea}} | {8{eb}} | {8{ec}} | {8{ed}})) ^ (four1 & four0 & 8'bx);

  // Two halves with their own writers, and several readers.
  wire [7:0] halves;
  two_writers #(.W(4)) u_low (.a(a[3:0]), .b(b[3:0]), .ea, .eb, .y(halves[3:0]));
  two_writers #(.W(4)) u_high (.a(c[3:0]), .b(d[3:0]), .ea(ec), .eb(ed), .y(halves[7:4]));
  assign slices = halves;
  assign middle = halves[5:2];
  wire [7:0] net;
  two_writers u_net (.a(c), .b(d), .ea, .eb, .y(net));
  assign same = net;
  assign flipped = net ^ a;
  always_ff @(posedge clk) state <= net;

  two_writers #(.W(72)) u_wide (.a({9{a}}), .b({b, {8{c}}}), .ea(ec), .eb(ed), .y(wide));

  // No shared net.
  always_comb begin
    case ({ea, eb})
      2'b01:   other = a;
      2'b10:   other = b;
      2'b11:   other = a & b;
      default: other = 'x;
    endcase
  end
endmodule

// No shared net: with r high the output is high for any value of the x, so no choice of it may hide the register.
module hold (
    input  logic clk,
    input  logic d,
    output logic r
);
  always_ff @(posedge clk) r <= d;
endmodule

module unknown_beside_register (
    input  logic clk,
    input  logic d,
    input  logic a,
    output logic q
);
  wire r;
  hold u_hold (.clk, .d, .r);
  assign q = r | ~(a & 1'bx);
endmodule

// No unknown: a signed bit that only a constant lets through to a wider output, which extends it with zeros.
module signed_input (
    input  logic              a,
    input  logic signed       s,
    output logic        [2:0] q
);
  wire one = ~((a & ~a) & a);
  assign q = one == s;
endmodule
