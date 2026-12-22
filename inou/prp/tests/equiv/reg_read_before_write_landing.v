module reg_read_before_write_landing(input clock, input reset, input en, input [7:0] add,
  output [8:0] sum, output [7:0] held, output [7:0] inv, output [3:0] low, output [8:0] next);
  reg [8:0] tmp;
  reg [7:0] h;
  assign next = tmp + {1'b0, add};
  assign sum  = tmp;
  assign held = h;
  assign inv  = ~h;
  assign low  = h[3:0];
  always @(posedge clock) begin
    if (reset) begin
      tmp <= 9'd0;
      h   <= 8'd0;
    end else begin
      tmp <= next;
      if (en) h <= add;
    end
  end
endmodule
