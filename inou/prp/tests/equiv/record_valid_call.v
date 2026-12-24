module record_valid_call (
    input        clock, reset, go, drop,
    input  [1:0] fill, pop,
    input  [3:0] a, b,
    output [1:0] live,
    output       dv, tv,
    output [3:0] d, s, t,
    output       h
);
  reg v0, v1;
  reg [3:0] d0, s0, t0, d1, s1, t1;
  assign live = {v1, v0};
  assign dv = v1;
  assign tv = v1 & ~drop;
  assign d = dv ? d1 : 4'd0;
  assign s = dv ? s1 : 4'd0;
  assign t = tv ? t1 : 4'd0;
  assign h = pop[1];
  always @(posedge clock) begin
    if (reset) begin
      v0 <= 1'b0;
      v1 <= 1'b0;
    end else begin
      if (fill[0]) v0 <= go;
      else if (pop[0]) v0 <= 1'b0;
      if (fill[1]) v1 <= v0 & ~drop;
      else if (pop[1]) v1 <= 1'b0;
    end
    if (fill[0]) begin
      d0 <= a;
      s0 <= b;
      t0 <= a ^ b;
    end
    if (fill[1]) begin
      d1 <= d0;
      s1 <= s0;
      t1 <= t0;
    end
  end
endmodule
