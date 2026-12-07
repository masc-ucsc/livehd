// Registers whose reset only becomes constant once the instance tie-offs cross the hierarchy
// (lhd_const_reset_fold_test.sh): async/sync x active-high/active-low x held asserted/released.
module ff_arn(input clk, input rst_n, input [3:0] d, output reg [3:0] q);
  always_ff @(posedge clk or negedge rst_n) if (!rst_n) q <= 4'd5; else q <= d;
endmodule
module ff_ar(input clk, input rst, input [3:0] d, output reg [3:0] q);
  always_ff @(posedge clk or posedge rst) if (rst) q <= 4'd5; else q <= d;
endmodule
module ff_srn(input clk, input rst_n, input [3:0] d, output reg [3:0] q);
  always_ff @(posedge clk) if (!rst_n) q <= 4'd5; else q <= d;
endmodule
module ff_sr(input clk, input rst, input [3:0] d, output reg [3:0] q);
  always_ff @(posedge clk) if (rst) q <= 4'd5; else q <= d;
endmodule
module ff_srv(input clk, input rst_n, input [3:0] d, input [3:0] r, output reg [3:0] q);
  always_ff @(posedge clk) if (!rst_n) q <= r; else q <= d;
endmodule
module ff_top(input clk, input [3:0] d, input [3:0] r,
    output [3:0] a0, output [3:0] a1, output [3:0] b0, output [3:0] b1,
    output [3:0] c0, output [3:0] c1, output [3:0] e0, output [3:0] e1, output [3:0] v0, output [3:0] v1);
  ff_arn ua0(.clk(clk), .rst_n(1'b0), .d(d), .q(a0));  // async active-low held asserted
  ff_arn ua1(.clk(clk), .rst_n(1'b1), .d(d), .q(a1));  // async active-low held released
  ff_ar  ub0(.clk(clk), .rst(1'b1),   .d(d), .q(b0));  // async active-high held asserted
  ff_ar  ub1(.clk(clk), .rst(1'b0),   .d(d), .q(b1));  // async active-high held released
  ff_srn uc0(.clk(clk), .rst_n(1'b0), .d(d), .q(c0));  // sync active-low held asserted
  ff_srn uc1(.clk(clk), .rst_n(1'b1), .d(d), .q(c1));  // sync active-low held released
  ff_sr  ue0(.clk(clk), .rst(1'b1),   .d(d), .q(e0));  // sync active-high held asserted
  ff_sr  ue1(.clk(clk), .rst(1'b0),   .d(d), .q(e1));  // sync active-high held released
  ff_srv uv0(.clk(clk), .rst_n(1'b0), .d(d), .r(r), .q(v0));  // sync asserted, signal value: a register on r
  ff_srv uv1(.clk(clk), .rst_n(1'b1), .d(d), .r(r), .q(v1));  // sync released, signal value
endmodule
