// cond_acc.v: expected behaviour. In-flight products complete after start falls.
module cond_acc(input clock, input reset, input start,
                input [7:0] a, input [7:0] b, output reg [31:0] total);
  reg        start_v1, start_v2;  // token valid, one bit per stage
  reg [15:0] s1, s2;            // payload: no reset, clocked only for a valid token
  always @(posedge clock) begin
    start_v1 <= reset ? 1'b0 : start;
    start_v2 <= reset ? 1'b0 : start_v1;
    if (start) s1 <= a * b;
    if (start_v1) s2 <= s1;
    if (reset)   total <= 32'd0;
    else if (start_v2) total <= total + s2;
  end
endmodule
