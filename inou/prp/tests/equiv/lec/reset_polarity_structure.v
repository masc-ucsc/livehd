/*
:lec_top: top
:lec_set: formal.engine=bmc formal.simfail=false
The reset prologue asserts a reset at the level its LOGIC needs, not at the
level the input's name suggests. The variants reset a register through bit 1
of `rst_v`, active low; by its name (`rst`, no `_n`) `rst_v` reads as active
high, so the prologue used to drive `rst_v` = 3, which leaves the register at
its power-on value, and the checked window drove 0, which holds it in reset.
The reference is the value the register keeps once reset.
*/
module top(input clk, input [1:0] rst_v, input d, output q);
  assign q = 1'b0;
endmodule
