module empty_reg_valid_write(input clock, input reset, input push, input kill, input [7:0] d,
                             output [7:0] q, output v, output c);
  reg       s_valid;
  reg [7:0] s, n;
  always @(posedge clock) begin
    if (reset)     s_valid <= 1'b0;
    else if (kill) s_valid <= 1'b0;
    else if (push) s_valid <= 1'b1;
    if (push) s <= d;
    if (reset) n <= 8'd0;
    else       n <= d;
  end
  assign v = s_valid;
  assign q = s ^ n;
  assign c = 1'b1;
endmodule
