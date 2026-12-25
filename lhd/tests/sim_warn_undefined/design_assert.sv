// A SystemVerilog assert is checked as a Pyrope one is; an `assume` only constrains a proof.
module design_assert_sv(input clk, input rst, input en, input [3:0] a, output logic [3:0] q);
  always_ff @(posedge clk) begin
    if (rst) q <= 0;
    else q <= a;
  end
  always_comb begin
    if (en) assert (q != 5);
  end
  sampled : assert property (@(posedge clk) disable iff (rst) q != 6);
  assume property (@(posedge clk) a != 7);
endmodule
