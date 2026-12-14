// The wire toy's consumer (tests/refmap_wire_test.sh): a one-place buffer. It takes a word (in_v &
// in_rdy, in_rdy = !full, a register) and offers it (o_v = full) until o_rdy. It stores only the
// word's low 3 bits, so it refines its spec wireBS only when in_dhi is 0: its assumption
// `in in_dhi=0`, which the producer wireA guarantees. rk and the sl_* are its rank and selectors.
module wireB(input clk, input in_v, input [2:0] in_dlo, input in_dhi, output in_rdy,
             output o_v, output [2:0] o_dlo, output o_dhi, input o_rdy,
             output rk, output [1:0] sl_in, output [1:0] sl_out);
  reg f;
  reg [2:0] q;
  always @(posedge clk) begin
    if (in_v && !f) begin
      f <= 1'b1;
      q <= in_dlo;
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
