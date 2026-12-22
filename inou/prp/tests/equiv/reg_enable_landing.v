module reg_enable_landing(input clock, input reset, input en, input kill, input [7:0] d, input [7:0] e,
  output [7:0] two, output [7:0] arms, output [7:0] count);
  reg [7:0] a, b, p, q, n;
  assign two   = b;
  assign arms  = q;
  assign count = n;
  always @(posedge clock) begin
    if (reset) begin
      a <= 0; b <= 0; p <= 0; q <= 0; n <= 0;
    end else begin
      if (en) begin a <= d; b <= a; p <= e; n <= n + 8'd1; end
      if (kill) q <= p; else if (en) q <= p ^ 8'd1;
    end
  end
endmodule
