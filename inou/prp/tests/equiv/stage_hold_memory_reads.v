module stage_hold_memory_reads(input clock, input reset, input v, input [7:0] a, input [1:0] i, input w,
                               output x, output y, output [7:0] xo, output [7:0] yo);
  reg       bank [0:3];
  reg       ___pipe0_s_valid, s_valid, ___pipe0_t_valid, t_valid;
  reg [7:0] ___pipe0_s, s, ___pipe0_t, t;
  always @(posedge clock) begin
    if (reset) begin
      bank[0] <= 0;
      bank[1] <= 0;
      bank[2] <= 0;
      bank[3] <= 0;
      ___pipe0_s_valid <= 0;
      s_valid          <= 0;
      ___pipe0_t_valid <= 0;
      t_valid          <= 0;
    end else begin
      bank[i] <= w;
      if (v) begin
        ___pipe0_s_valid <= bank[i];
        s_valid          <= ___pipe0_s_valid;
        ___pipe0_t_valid <= w;
        t_valid          <= ___pipe0_t_valid;
      end
    end
    if (v) begin
      ___pipe0_s <= a;
      s          <= ___pipe0_s;
      ___pipe0_t <= a;
      t          <= ___pipe0_t;
    end
  end
  assign x  = s_valid;
  assign y  = t_valid;
  assign xo = s_valid ? s : 8'd0;
  assign yo = t_valid ? t : 8'd0;
endmodule
