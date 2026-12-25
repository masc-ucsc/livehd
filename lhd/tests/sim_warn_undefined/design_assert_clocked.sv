// The asserts of a clocked process are made at its own edge, on the values before it, as those of a Pyrope body are.
module design_assert_checker(input logic clk, input logic [7:0] d);
  always_ff @(posedge clk) assert (d != 8'd8);
endmodule
module design_assert_clocked(input logic clk, input logic aresetn, input logic en, input logic [7:0] d, output logic [7:0] q);
  logic l, g;
  always_latch if (!clk) l = en;
  assign g = clk & l;
  always_ff @(posedge clk or negedge aresetn) if (!aresetn) q <= 8'd0; else q <= d;
  always_ff @(posedge clk) assert (d != 8'd9);
  always_ff @(posedge g) assert (d != 8'd10);
  always_ff @(negedge clk) assert (d != 8'd11);
  design_assert_checker c(.clk(clk), .d(d));
endmodule
