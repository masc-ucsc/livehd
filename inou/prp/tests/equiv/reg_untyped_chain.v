module reg_untyped_chain(input clock, input reset, input [7:0] a, output [7:0] o);
  reg [7:0] r1;
  reg [7:0] r2;
  always @(posedge clock) begin
    if (reset) begin
      r1 <= 8'd0;
      r2 <= 8'd0;
    end else begin
      r1 <= a;
      r2 <= r1;
    end
  end
  assign o = r2;
endmodule
