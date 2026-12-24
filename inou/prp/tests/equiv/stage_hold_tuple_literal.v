module stage_hold_tuple_literal(input clock, input reset, input v, input [7:0] d, input hold, output ov, output [7:0] a, output [3:0] b);
  reg       s_valid;
  reg [7:0] \s.a ;
  reg [3:0] \s.b ;
  always @(posedge clock) begin
    if (reset) s_valid <= 0; else if (!hold) s_valid <= v;
    if (!hold) begin \s.a  <= d; \s.b  <= 4'd3; end
  end
  assign ov = s_valid;
  assign a  = s_valid ? \s.a  : 8'd0;
  assign b  = s_valid ? \s.b  : 4'd0;
endmodule
