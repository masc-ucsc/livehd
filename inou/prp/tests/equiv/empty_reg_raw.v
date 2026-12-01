module empty_reg_raw(input clock, input en, input [7:0] d, output [7:0] q, output v, output w);
  reg [7:0] s, b;
  always @(posedge clock) begin
    if (en) begin
      s <= d;
      b <= d;
    end
  end
  assign q = s ^ b;
  assign v = 1'b1;
  assign w = 1'b1;
endmodule
