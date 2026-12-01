// Active-low asynchronous reset written as NESTED loops over a two-dimensional
// memory: entry [i][j] resets to 16*i + j + 1.
module amr_nested(input clk, input rst_n, input we, input wi, input [1:0] wj, input [7:0] wd,
                  input ri, input [1:0] rj, output [7:0] rd, output [63:0] all);
  reg [7:0] m [0:1][0:3];
  integer i, j;
  always @(posedge clk or negedge rst_n)
    if (!rst_n) begin
      for (i = 0; i < 2; i = i + 1)
        for (j = 0; j < 4; j = j + 1)
          m[i][j] <= 8'(i * 16 + j + 1);
    end else if (we) m[wi][wj] <= wd;
  assign rd  = m[ri][rj];
  assign all = {m[1][3], m[1][2], m[1][1], m[1][0], m[0][3], m[0][2], m[0][1], m[0][0]};
endmodule
