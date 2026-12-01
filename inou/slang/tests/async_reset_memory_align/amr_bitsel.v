// Active-low asynchronous reset taken from ONE BIT of a wider input.
module amr_bitsel(input clk, input [1:0] rst_v, input we, input [1:0] wa, input [7:0] wd, input [1:0] ra,
                  output [7:0] rd, output [31:0] all);
  reg [7:0] m [0:3];
  integer k;
  always @(posedge clk or negedge rst_v[1])
    if (!rst_v[1]) begin
      for (k = 0; k < 4; k = k + 1) m[k] <= 8'(k + 7);
    end else if (we) m[wa] <= wd;
  assign rd  = m[ra];
  assign all = {m[3], m[2], m[1], m[0]};
endmodule
