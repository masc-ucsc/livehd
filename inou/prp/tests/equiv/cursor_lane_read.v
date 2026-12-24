module cursor_lane_read(input clock, input reset, input [2:0] i, input [2:0] j, input k, input we, input [7:0] d, output [7:0] r);
  lanes lanes(.clock(clock), .reset(reset), .a(k ? j % 3'd5 : i % 3'd5), .we(we), .d(d), .r(r));
endmodule
module lanes(input clock, input reset, input [2:0] a, input we, input [7:0] d, output [7:0] r);
  reg [7:0] m [0:4];
  integer n;
  always @(posedge clock)
    if (reset) for (n = 0; n < 5; n = n + 1) m[n] <= 0;
    else if (we) m[0] <= d;
  assign r = m[a];
endmodule
