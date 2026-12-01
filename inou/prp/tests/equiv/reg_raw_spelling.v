// reg_raw_spelling.prp: two raw registers (no reset port), always valid.
module reg_raw_spelling(input clock, input en, input [7:0] d,
                        output [7:0] q, output v, output w);
  reg [7:0] a;
  reg [7:0] b;
  always @(posedge clock) begin
    if (en) begin
      a <= d;
      b <= ~d;
    end
  end
  assign q = a ^ b;
  assign v = 1'b1;
  assign w = 1'b1;
endmodule
