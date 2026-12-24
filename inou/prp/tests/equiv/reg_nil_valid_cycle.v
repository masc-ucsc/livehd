module reg_nil_valid_cycle(input clock, input reset, input c, input [7:0] a, output v, output [7:0] o, output v2, output [7:0] o2);
  reg [7:0] s1, s, r, q;
  reg       c_v1, c_v2, r_valid, q_valid;
  always @(posedge clock) begin
    s1 <= a;
    s <= s1;
    if (c_v2) r <= s;
    if (c_v2) q <= s;
    if (reset) begin
      c_v1 <= 0;
      c_v2 <= 0;
      r_valid <= 0;
      q_valid <= 0;
    end else begin
      c_v1 <= c;
      c_v2 <= c_v1;
      if (c_v2) r_valid <= 1;
      q_valid <= c_v2;
    end
  end
  assign v  = r_valid;
  assign o  = r_valid ? r : 8'd0;
  assign v2 = q_valid;
  assign o2 = q_valid ? q : 8'd0;
endmodule
