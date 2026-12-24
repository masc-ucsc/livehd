module reg_pin_attr_at_declaration(input clock, input reset, input [7:0] a, input h, input k, input e, output [7:0] x, output [7:0] y);
  reg [7:0] s, t;
  always @(posedge clock) begin
    if (reset | h) s <= 0; else if (e)  s <= a;
    if (reset | k) t <= 0; else if (!e) t <= a;
  end
  assign x = s;
  assign y = t;
endmodule
