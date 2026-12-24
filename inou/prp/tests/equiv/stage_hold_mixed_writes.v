module stage_hold_mixed_writes(input clock, input reset, input go, input [7:0] a, input hold, input clr, input set, output [7:0] nested, output [7:0] order,
                               output [7:0] last, output lv, output [7:0] count, output [7:0] m,
                               output ev, output [7:0] els, output [7:0] held, output fv, output [7:0] fwd);
  reg [7:0] t, p, r1, r2, r3, r4, r5, r6, r7;
  reg [7:0] bank [0:1];
  reg       t_valid, r3_valid, r5_valid, r7_valid, go_v1, clr_v1, set_v1;
  assign held = (go & t_valid) ? t : r6;
  assign fv = r7_valid | (go_v1 & t_valid);
  assign fwd = !fv ? 8'd0 : (go_v1 & t_valid) ? p : r7;
  always @(posedge clock) begin
    p <= a;
    if (!hold) t <= a;
    if (go_v1 & t_valid) r7 <= p;
    if (go_v1) r3 <= p; else if (t_valid) r3 <= t;
    if (go_v1) begin
      if (t_valid) r5 <= p; else if (!clr_v1 & set_v1) r5 <= 9;
    end
    if (reset) begin
      t_valid  <= 0;
      go_v1      <= 0;
      r1       <= 0;
      r2       <= 0;
      r3_valid <= 0;
      r5_valid <= 0;
      r4       <= 0;
      r6       <= 0;
      r7_valid <= 0;
      bank[0]  <= 0;
      bank[1]  <= 0;
      clr_v1   <= 0;
      set_v1   <= 0;
    end else begin
      go_v1 <= go;
      clr_v1 <= clr;
      set_v1 <= set;
      if (!hold) t_valid <= 1;
      if (go_v1 & t_valid) r1 <= p;
      r6 <= held;
      r7_valid <= fv;
      if (t_valid & hold) r2 <= 1; else if (go_v1) r2 <= p;
      if (go_v1 | t_valid) r3_valid <= 1;
      if (go_v1) begin
        if (t_valid) r5_valid <= 1; else if (clr_v1) r5_valid <= 0; else if (set_v1) r5_valid <= 1;
      end
      if (t_valid & hold) r4 <= t; else if (go) r4 <= r4 + 1;
      if (go_v1 & t_valid) bank[1] <= p;
    end
  end
  assign nested = r1;
  assign order  = r2;
  assign last   = r3_valid ? r3 : 8'd0;
  assign lv     = r3_valid;
  assign count  = r4;
  assign m      = bank[1];
  assign ev     = r5_valid;
  assign els    = r5_valid ? r5 : 8'd0;
endmodule
