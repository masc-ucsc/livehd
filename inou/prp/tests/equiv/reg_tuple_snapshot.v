module reg_tuple_snapshot(input clock, input reset, input [7:0] d, f,
                          output [7:0] a, b, last);
  reg [7:0] \r.a , \r.b ;
  assign a = d;
  assign b = \r.b ;
  assign last = 8'd3;
  always @(posedge clock) begin
    if (reset) begin
      \r.a <= 8'd1;
      \r.b <= 8'd2;
    end else begin
      \r.a <= 8'd3;
      \r.b <= f;
    end
  end
endmodule
