// `gray` is not automatic, so `i` is one static variable that both clock domains write. Every call sets it
// before using it: nothing reads the stored value, and it needs no flop (lhd_ff_merge).
module ff_merge_unread (
    input clk_a, clk_b, rst_b,
    input [3:0] a, b,
    output reg [3:0] x, y
);
  function [3:0] gray(input [3:0] g);
    integer i;
    for (i = 0; i < 4; i = i + 1) gray[i] = ^(g >> i);
  endfunction

  always @(posedge clk_a) x <= gray(a);
  always @(posedge clk_b or posedge rst_b)
    if (rst_b) y <= 0;
    else y <= gray(b);
endmodule
