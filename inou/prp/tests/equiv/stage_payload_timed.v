// stage_payload_timed.v: every payload stage loads under the token valid at
// the cycle it loads, except y's first stage, which loads before c1 exists.
module stage_payload_timed(input clock, input go, input start, input [15:0] a, input [7:0] b,
                           output [8:0] o, output [7:0] p, output [7:0] q);
  reg       go_v1, go_v2, c1_v1;  // token valids (power-on empty)
  reg       c1;                   // stage[1] c1 = start
  reg [8:0] ___pipe0_t, t;
  reg [2:0] ___pipe0_w, w;
  reg [7:0] ___pipe0_y, y;
  initial begin
    go_v1 = 1'b0;
    go_v2 = 1'b0;
    c1_v1 = 1'b0;
  end
  always @(posedge clock) begin
    go_v1 <= go;
    go_v2 <= go_v1;
    c1    <= start;
    c1_v1 <= c1;
    if (go)    ___pipe0_t <= {1'b0, a[15:8]} + 9'd1;
    if (go_v1) t <= ___pipe0_t;
    if (go)    ___pipe0_w <= 3'd7;
    if (go_v1) w <= ___pipe0_w;
    ___pipe0_y <= b;
    if (c1)    y <= ___pipe0_y;
  end
  assign o = go_v2 ? t : 9'd0;
  assign q = go_v2 ? {5'd0, w} : 8'd0;
  assign p = c1_v1 ? y : 8'd0;
endmodule
