// The wire toy's producer (tests/refmap_wire_test.sh): a registered channel (v, d_lo, d_hi) carrying the
// counts 0, 1, ..., 7, 0, ... A new word is loaded at the start and after each handshake (v & rdy).
// The counter c has 4 bits and wraps at 8, so d_hi (bit 3 of the word) is 0: the guarantee the
// consumer wireB assumes (`active !d_hi` in wireA.refmap, `in in_dhi=0` in wireB.refmap).
// i_c, a_k, rk and sl are its observers (the invariant, the map, the rank and the selector).
module wireA(input clk, input rdy, output v, output [2:0] d_lo, output d_hi,
             output i_c, output [2:0] a_k, output rk, output sl);
  reg vr;
  reg [3:0] dr, c;
  always @(posedge clk) begin
    if (!vr || rdy) begin
      vr <= 1'b1;
      dr <= c;
      c <= (c == 4'd7) ? 4'd0 : c + 4'd1;
    end
  end
  assign v = vr;
  assign d_lo = dr[2:0];
  assign d_hi = dr[3];
  assign i_c = c < 4'd8 && dr < 4'd8 && (vr ? c[2:0] == dr[2:0] + 3'd1 : c == 4'd0);
  assign a_k = vr ? dr[2:0] : c[2:0];
  assign rk = !vr;
  assign sl = vr;
endmodule
