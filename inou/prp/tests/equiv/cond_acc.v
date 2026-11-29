// cond_acc.v: expected behaviour. In-flight products complete after start falls.
// The task page writes it flat (one payload flop per stage, s1 and s2, clocked
// only for a valid token); here the pipe stays an instance, as the Pyrope does,
// so the state pairs by name (subtask H): the pipe's payload stages
// ___pipe0_c and c load only under the token valid at their stage (the call's
// activation, here `go`, and its own one-bit chain valid_v1, power-on 0 since
// the pipe has no reset). The Pyrope pipe's activation port is the minted
// `__valid`; a Verilog port spelled `__valid` would read back as that
// activation (a whole-callee clock gate) in the v2prp2v round trip.
module mul(input [7:0] a, input [7:0] b, output reg [15:0] c, input go, input clock);
  reg        valid_v1;    // token valid at stage 1
  reg [15:0] ___pipe0_c;  // payload, stage 1
  initial valid_v1 = 1'b0;
  always @(posedge clock) begin
    valid_v1 <= go;
    if (go) ___pipe0_c <= a * b;
    if (valid_v1) c <= ___pipe0_c;
  end
endmodule

module cond_acc(input clock, input reset, input start,
                input [7:0] a, input [7:0] b, output reg [31:0] total);
  reg        start_v1, start_v2;  // token valid, one bit per stage
  wire [15:0] s2;
  mul r(.a(a), .b(b), .c(s2), .go(start), .clock(clock));
  always @(posedge clock) begin
    start_v1 <= reset ? 1'b0 : start;
    start_v2 <= reset ? 1'b0 : start_v1;
    if (reset)   total <= 32'd0;
    else if (start_v2) total <= total + s2;
  end
endmodule
