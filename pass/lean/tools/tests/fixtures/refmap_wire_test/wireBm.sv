// The wire toy's consumer mutant: it stores the word plus 1; its check must fail (comm).
module wireBm(input clk, input in_v, input [2:0] in_dlo, input in_dhi, output in_rdy,
              output o_v, output [2:0] o_dlo, output o_dhi, input o_rdy,
              output rk, output [1:0] sl_in, output [1:0] sl_out);
  reg f;
  reg [2:0] q;
  always @(posedge clk) begin
    if (in_v && !f) begin
      f <= 1'b1;
      q <= in_dlo + 3'd1;
    end else if (f && o_rdy) f <= 1'b0;
  end
  assign in_rdy = !f;
  assign o_v = f;
  assign o_dlo = q;
  assign o_dhi = 1'b0;
  assign rk = 1'b0;
  assign sl_in = 2'd1;
  assign sl_out = 2'd2;
endmodule
