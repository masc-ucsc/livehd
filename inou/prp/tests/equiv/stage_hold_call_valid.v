module stage_hold_call_valid(input clock, input reset, input v, input w, input [7:0] a, input [7:0] b, input hold,
                             output x, output y, output [7:0] xo, output [7:0] yo, output rv, output [7:0] ro, output hv,
                             output [7:0] ho);
  reg        ___pipe0_s_valid, s_valid, ___pipe0_t_valid, t_valid, r_valid;
  reg  [7:0] ___pipe0_s, s, ___pipe0_t, t, r;
  wire [7:0] held;
  always @(posedge clock) begin
    if (reset) begin
      ___pipe0_s_valid <= 0;
      s_valid          <= 0;
      ___pipe0_t_valid <= 0;
      t_valid          <= 0;
    end else if (!hold) begin
      ___pipe0_s_valid <= v;
      s_valid          <= ___pipe0_s_valid;
      ___pipe0_t_valid <= w;
      t_valid          <= ___pipe0_t_valid;
    end
    if (!hold) begin
      ___pipe0_s <= a;
      s          <= ___pipe0_s;
      ___pipe0_t <= b;
      t          <= ___pipe0_t;
    end
    if (reset) r_valid <= 0; else r_valid <= v;
    r <= a;
  end
  hold1 h(.clock(clock), .reset(reset), .v(v), .a(a), .hold(hold), .o(held), .o__valid(hv));
  assign x  = s_valid;
  assign y  = t_valid;
  assign xo = s_valid ? s : 8'd0;
  assign yo = t_valid ? t : 8'd0;
  assign rv = r_valid;
  assign ro = r_valid ? r : 8'd0;
  assign ho = hv ? held : 8'd0;
endmodule

module hold1(input clock, input reset, input v, input [7:0] a, input hold, output [7:0] o, output o__valid);
  reg       s_valid;
  reg [7:0] s;
  always @(posedge clock) begin
    if (reset) s_valid <= 0; else if (!hold) s_valid <= v;
    if (!hold) s <= a;
  end
  assign o       = s;
  assign o__valid = s_valid;
endmodule
