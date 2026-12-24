// `__li<k>` numbers the iterations of the unit, across both loops.
module loop_delay_chain(input clock, input hold, input [3:0] a, output [3:0] held, output [3:0] moved);
  reg [3:0] r__li0, r__li1, r__li2;
  reg [3:0] c__li3, c__li4, c__li5;
  always @(posedge clock) begin
    if (!hold) begin
      r__li0 <= a;
      r__li1 <= r__li0;
      r__li2 <= r__li1;
    end
    c__li3 <= a;
    c__li4 <= c__li3;
    c__li5 <= c__li4;
  end
  assign held  = r__li2;
  assign moved = c__li5;
endmodule
