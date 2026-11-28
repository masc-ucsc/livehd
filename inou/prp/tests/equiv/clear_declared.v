module clear_declared(input clock, input reset, input clr, input en, input [7:0] d,
                      output [7:0] q, output [7:0] a, output v, output [7:0] s, output [7:0] raw, output f);
  reg [7:0] r, ar, e, k, w;
  reg       e_valid;                  // the empty register's valid; its payload `e` keeps no reset
  always @(posedge clock) begin
    if (reset || clr) r <= 8'd3; else if (en) r <= d;
    if (reset || clr) e_valid <= 1'b0; else if (en) e_valid <= 1'b1;
    if (en) e <= d;
    if (reset) k <= 8'd1; else if (en) k <= d;
    if (en) w <= d;
  end
  always @(posedge clock or posedge reset) begin
    if (reset)    ar <= 8'd5;
    else if (clr) ar <= 8'd5;
    else if (en)  ar <= d;
  end
  assign q   = r;
  assign a   = ar;
  assign v   = e_valid;
  assign s   = k;
  assign raw = w;
  assign f   = clr;
endmodule
