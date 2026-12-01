// The child keeps its minted `clear` input; the caller binds it to `flush`
// and gains no `clear` port of its own.
module cnt(input clock, input reset, input clear, input en, output [7:0] c, output [7:0] n);
  reg [7:0] count, total;
  always @(posedge clock) begin
    if (reset || clear) count <= 8'd0; else if (en) count <= count + 8'd1;
    if (reset)          total <= 8'd0; else if (en) total <= total + 8'd1;
  end
  assign c = count;
  assign n = total;
endmodule
module clear_top(input clock, input reset, input en, input flush,
                 output [7:0] c, output [7:0] n);
  cnt u(.clock(clock), .reset(reset), .clear(flush), .en(en), .c(c), .n(n));
endmodule
