module reglanes(input clock, input [3:0] x, input [7:0] y, output [7:0] a,b,c,d);
  reg [3:0] tag;
  reg [7:0] data;
  always @(posedge clock) begin
    tag <= x;
    data <= y;
  end
  assign a = data ^ {4'b0, tag ^ 4'd1};
  assign b = (y ^ 8'd7) ^ {4'b0, x};
  assign c = data ^ 8'd7;
  assign d = x[0] ? c : data;
endmodule
