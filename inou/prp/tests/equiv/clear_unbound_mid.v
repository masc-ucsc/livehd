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
