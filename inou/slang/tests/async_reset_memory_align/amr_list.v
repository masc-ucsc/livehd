// Active-high asynchronous reset whose arm is a LIST of element assignments,
// to a descending [3:0] memory.
module amr_list(input clk, input rst, input we, input [1:0] wa, input [3:0] wd, input [1:0] ra,
                output [3:0] rd, output [15:0] all);
  reg [3:0] n [3:0];
  always @(posedge clk or posedge rst)
    if (rst) begin
      n[0] <= 4'h1;
      n[1] <= 4'h2;
      n[2] <= 4'h4;
      n[3] <= 4'h8;
    end else if (we) n[wa] <= wd;
  assign rd  = n[ra];
  assign all = {n[3], n[2], n[1], n[0]};
endmodule
