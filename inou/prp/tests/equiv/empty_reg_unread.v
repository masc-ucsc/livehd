module empty_reg_unread(input clock, input en, input [7:0] d, output [7:0] q, output k);
  reg [7:0] s;
  always @(posedge clock) begin
    if (en) s <= d;
  end
  assign q = s;
  assign k = 1'b1;
endmodule
