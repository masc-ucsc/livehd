// Active-high asynchronous reset on a module input. Every entry resets to the
// same constant, so the reset contents are one scalar.
module amr_high(input clk, input rst, input we, input [1:0] wa, input [7:0] wd, input [1:0] ra,
                output [7:0] rd, output [31:0] all);
  reg [7:0] m [0:3];
  integer k;
  always @(posedge clk or posedge rst)
    if (rst) begin
      for (k = 0; k < 4; k = k + 1) m[k] <= 8'h5a;
    end else if (we) m[wa] <= wd;
  assign rd  = m[ra];
  assign all = {m[3], m[2], m[1], m[0]};
endmodule
