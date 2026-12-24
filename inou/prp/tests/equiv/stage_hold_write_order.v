module stage_hold_write_order(input clock, input reset, input go, input set, input x, input [7:0] a, input h, output [7:0] split, output [7:0] row,
                              output [7:0] two, output twov, output [7:0] call, output nv, output [7:0] nval, output mv, output [7:0] mval,
                              output [7:0] first);
  reg [7:0] t, p, r1, r2, r3, r4, r5;
  reg [7:0] bank [0:3];
  reg       t_valid, r2_valid, r4_valid, go_v1, set_v1;
  always @(posedge clock) begin
    p <= a;
    if (h) t <= a;
    if (go_v1) r2 <= 105; else if (t_valid) r2 <= p;
    if (go_v1) r4 <= p;
    if (reset) begin
      t_valid  <= 0;
      go_v1    <= 0;
      set_v1   <= 0;
      r1       <= 0;
      r2_valid <= 0;
      r3       <= 0;
      r4_valid <= 0;
      r5       <= 0;
      bank[0]  <= 0;
      bank[1]  <= 0;
      bank[2]  <= 0;
      bank[3]  <= 0;
    end else begin
      go_v1  <= go;
      set_v1 <= set;
      if (h) t_valid <= 1;
      if (t_valid & x) r1 <= t; else if (go_v1) r1 <= p; else if (set_v1) r1 <= 9;
      if (go & t_valid) bank[1] <= 3;
      if (go_v1 | t_valid) r2_valid <= 1;
      if (t_valid) r3 <= r3 + 1;
      if (go_v1) r4_valid <= 1; else if (t_valid) r4_valid <= 0;
      if (go) r5 <= r5 + 2; else if (t_valid) r5 <= t; else r5 <= r5 + 1;
    end
  end
  assign split = r1;
  assign row   = bank[1];
  assign two   = r2_valid ? r2 : 8'd0;
  assign twov  = r2_valid;
  assign call  = r3;
  assign nv    = r4_valid;
  assign nval  = r4_valid ? r4 : 8'd0;
  assign mv    = t_valid | go_v1;
  assign mval  = t_valid ? p ^ 8'd1 : go_v1 ? p : 8'd0;
  assign first = r5;
endmodule
