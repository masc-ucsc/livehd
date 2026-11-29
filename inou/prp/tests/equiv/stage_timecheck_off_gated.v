// The gated-freeze model of stage_timecheck_off_gated.prp: the caller's clock
// gate (go | reset) written as register enables of the callee instance `v`.
module stage_timecheck_off_gated(input clock, input reset, input go, input [7:0] a, output [7:0] o);
  wire [7:0] s;
  acc v(.clock(clock), .reset(reset), .en(go), .a(a), .s(s));
  assign o = go ? s : 8'd0;
endmodule

// `d` has no reset (a stage flop); it loads whenever the gated clock ticks,
// reset included.
module acc(input clock, input reset, input en, input [7:0] a, output [7:0] s);
  reg [7:0] d;
  reg [7:0] sum;
  always @(posedge clock) begin
    if (en | reset) d <= a;
    if (reset) sum <= 8'd0;
    else if (en) sum <= sum + d;
  end
  assign s = sum;
endmodule
