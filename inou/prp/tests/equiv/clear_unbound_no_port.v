module cnt(input clock, input reset, input clear, input en, output [7:0] c);
  reg [7:0] count;
  always @(posedge clock) begin
    if (reset || clear) count <= 8'd0; else if (en) count <= count + 8'd1;
  end
  assign c = count;
endmodule
module mid(input clock, input reset, input en, output [7:0] c);
  cnt u(.clock(clock), .reset(reset), .clear(1'b0), .en(en), .c(c));
endmodule
module clear_unbound_no_port(input clock, input reset, input en, input flush,
                             output [7:0] a, output [7:0] b, output [7:0] t);
  reg [7:0] own;
  always @(posedge clock) begin
    if (reset) own <= 8'd0; else if (en) own <= own + 8'd2;
  end
  assign t = own;
  cnt x(.clock(clock), .reset(reset), .clear(flush), .en(en), .c(a));
  mid y(.clock(clock), .reset(reset), .en(en), .c(b));
endmodule
