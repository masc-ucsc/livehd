// stage_payload_split.v: the payload stages load only for a valid token.
module stage_payload_split(input clock, input start, input [7:0] a, input [7:0] b,
                           output [8:0] x2);
  reg       start_v1, start_v2;  // token valid at stages 1 and 2 (power-on empty)
  reg [8:0] ___pipe0_x, x;       // payload, stages 1 and 2
  initial begin
    start_v1 = 1'b0;
    start_v2 = 1'b0;
  end
  always @(posedge clock) begin
    start_v1 <= start;
    start_v2 <= start_v1;
    if (start)    ___pipe0_x <= a + b;
    if (start_v1) x <= ___pipe0_x;
  end
  assign x2 = start_v2 ? x : 9'd0;
endmodule
