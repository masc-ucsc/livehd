/*
:lec_expect: refuted
Negative control: the register resets to 1, so `q` is 1 after reset.
*/
module top(input clk, input [1:0] rst_v, input d, output q);
  reg r;
  always @(posedge clk or negedge rst_v[1])
    if (!rst_v[1]) r <= 1'b1;
    else r <= r & d;
  assign q = r;
endmodule
