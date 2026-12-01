// The statement-level merge reads opt one cycle ago (the token valid of
// stage 1); the if-expression keeps the current opt.
module stage_if_glue(input clock, input reset, input opt, input [7:0] a,
                     output [7:0] o, output [7:0] p, output reg [7:0] n);
  reg [7:0] t;
  reg       opt_v1;
  always @(posedge clock) begin
    t      <= a;
    opt_v1 <= reset ? 1'b0 : opt;
    if (reset)    n <= 8'd0;
    else if (opt) n <= n + 8'd1;
  end
  assign o = opt    ? t : 8'd0;
  assign p = opt_v1 ? t : 8'd0;
endmodule
