// reg_initial_nil.prp: s resets to 5; u is raw (no reset).
module reg_initial_nil(input clock, input reset, input en, input [7:0] d,
                       output [7:0] q, output [7:0] p);
  reg [7:0] s;
  reg [7:0] u;
  always @(posedge clock) begin
    if (reset) s <= 8'd5;
    else if (en) s <= d;
    if (en) u <= ~d;
  end
  assign q = s;
  assign p = u;
endmodule
