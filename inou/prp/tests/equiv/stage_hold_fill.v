module stage_hold_fill(input clock, input reset, input v, input [7:0] a, input en, output ov, output [7:0] o);
  reg       ___pipe0_s_valid, s_valid;
  reg [7:0] ___pipe0_s, s;
  wire      load = en | !s_valid;
  always @(posedge clock) begin
    if (reset) begin
      ___pipe0_s_valid <= 0;
      s_valid          <= 0;
    end else if (load) begin
      ___pipe0_s_valid <= v;
      s_valid          <= ___pipe0_s_valid;
    end
    if (load) begin
      ___pipe0_s <= a;
      s <= ___pipe0_s;
    end
  end
  assign ov = s_valid;
  assign o  = s_valid ? s : 8'd0;
endmodule
