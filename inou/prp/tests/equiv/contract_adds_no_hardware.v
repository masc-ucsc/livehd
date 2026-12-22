module contract_adds_no_hardware(
  input clock, input reset, input go, input [7:0] a, input hold,
  output [7:0] o, output done);
  reg v1, v2;
  reg [7:0] x1, x2;
  assign o = x2;
  assign done = v2;
  always @(posedge clock) begin
    if (reset) begin
      v1 <= 1'b0; v2 <= 1'b0; x1 <= 8'd0; x2 <= 8'd0;
    end else begin
      v2 <= v1 & ~hold;
      x2 <= x1;
      if (~(hold & v1)) begin
        v1 <= go;
        x1 <= a;
      end
    end
  end
endmodule
