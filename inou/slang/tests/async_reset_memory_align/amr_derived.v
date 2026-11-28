// Active-low asynchronous reset DERIVED from two inputs: scan mode holds the
// memory out of reset.
module amr_derived(input clk, input rst_a, input scan, input we, input [1:0] wa, input [7:0] wd, input [1:0] ra,
                   output [7:0] rd, output [31:0] all);
  reg [7:0] m [0:3];
  integer k;
  wire rst_n = scan ? 1'b1 : rst_a;
  always @(posedge clk or negedge rst_n)
    if (!rst_n) begin
      for (k = 0; k < 4; k = k + 1) m[k] <= 8'h5a;
    end else if (we) m[wa] <= wd;
  assign rd  = m[ra];
  assign all = {m[3], m[2], m[1], m[0]};
endmodule
