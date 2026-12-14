// The wire toy's producer mutant: the counter wraps at 16, so d_hi becomes 1 at the count 8 and
// wireA's guarantee (`active !d_hi`) fails (tests/refmap_wire_test.sh).
module wireAm(input clk, input rdy, output v, output [2:0] d_lo, output d_hi,
              output i_c, output [2:0] a_k, output rk, output sl);
  reg vr;
  reg [3:0] dr, c;
  always @(posedge clk) begin
    if (!vr || rdy) begin
      vr <= 1'b1;
      dr <= c;
      c <= c + 4'd1;
    end
  end
  assign v = vr;
  assign d_lo = dr[2:0];
  assign d_hi = dr[3];
  assign i_c = vr ? c == dr + 4'd1 : c == 4'd0;
  assign a_k = vr ? dr[2:0] : c[2:0];
  assign rk = !vr;
  assign sl = vr;
endmodule
