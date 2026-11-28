module leaf(input clock, input reset, input clear, input en, output [3:0] q);
  reg [3:0] c;
  always @(posedge clock) begin
    if (reset || clear) c <= 4'd1; else if (en) c <= c + 4'd1;
  end
  assign q = c;
endmodule
module mid(input clock, input reset, input clear, input en, output [3:0] q);
  leaf u(.clock(clock), .reset(reset), .clear(clear), .en(en), .q(q));
endmodule
module incr(input [3:0] a, output [4:0] q);
  assign q = a + 5'd1;
endmodule
module own(input clock, input reset, input clear, input en, output [5:0] q);
  reg [5:0] c;
  always @(posedge clock) begin
    if (reset || clear) c <= 6'd2; else if (en) c <= c + 6'd1;
  end
  assign q = c;
endmodule
module clear_flood(input clock, input reset, input clr, input kill, input en,
                   output [3:0] a, output [4:0] b, output [5:0] g);
  own  o(.clock(clock), .reset(reset), .clear(kill), .en(en), .q(g));
  mid  m(.clock(clock), .reset(reset), .clear(clr), .en(en), .q(a));
  incr p(.a(a), .q(b));
endmodule
