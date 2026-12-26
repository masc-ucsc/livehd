// The control of the verilog_origin check: a `~` of an untyped sum compiles only while the flag is set.
module flag_control(input signed [7:0] a, output [7:0] y);
  assign y = ~(a + 8'sd1);
endmodule
