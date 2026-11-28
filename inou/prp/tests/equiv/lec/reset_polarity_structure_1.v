/*
Positive control: `r` resets to 0 while rst_v[1] is low and then keeps 0
(`r & d`), so after the reset prologue `q` is always 0. Refuted when the
prologue drove `rst_v` to its name's level: `r` then starts the window at a
free power-on value.
*/
module top(input clk, input [1:0] rst_v, input d, output q);
  reg r;
  always @(posedge clk or negedge rst_v[1])
    if (!rst_v[1]) r <= 1'b0;
    else r <= r & d;
  assign q = r;
endmodule
