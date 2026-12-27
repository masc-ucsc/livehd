// Like ff_merge_unread.sv, but `x` reads the value `t` kept from an earlier cycle when `en` is low. The
// writers are on two clocks, so no single flop holds it (lhd_ff_merge).
module ff_merge_unread_bad (
    input clk_a, clk_b, en,
    input [3:0] a, b,
    output reg [3:0] x, y
);
  reg [3:0] t;
  always @(posedge clk_a) begin
    if (en) t = a;
    x <= t;
  end
  always @(posedge clk_b) begin
    t = b;
    y <= t;
  end
endmodule
