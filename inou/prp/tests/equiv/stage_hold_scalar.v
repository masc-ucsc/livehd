module stage_hold_scalar(input clock, input reset, input v, input [7:0] d, input hold, input kill,
                         output [7:0] o, output ov);
  reg       ___pipe0_s_valid, s_valid, u_valid;
  reg [7:0] ___pipe0_s, s, u;
  always @(posedge clock) begin
    if (reset | kill) begin
      ___pipe0_s_valid <= 1'b0;
      s_valid          <= 1'b0;
    end else if (!hold) begin
      ___pipe0_s_valid <= v;
      s_valid          <= ___pipe0_s_valid;
    end
    if (reset)      u_valid <= 1'b0;
    else if (!hold) u_valid <= 1'b1;
    if (!hold) begin
      ___pipe0_s <= d;
      s          <= ___pipe0_s;
      u          <= d;
    end
  end
  assign ov = s_valid;
  assign o  = s_valid ? s : u_valid ? u : 8'd0;
endmodule
