// cond_pipe_one_chain.v: one token valid chain (start_v1..start_v3, power-on
// empty: the unit has no reset), shared by the pipe's payload stages and the
// caller's result valid. The pipe's activation port is named go and its tap
// inputs v1/v2 (the Pyrope pipe has the minted __valid, __valid_v1 and
// __valid_v2; a Verilog port spelled __valid would read back as the
// activation in the v2prp2v round trip).
module mul(input [7:0] a, input [7:0] b, output reg [15:0] c, input go, input clock,
           input v1, input v2);
  reg [15:0] ___pipe0_c, ___pipe1_c;  // payload, stages 1 and 2
  always @(posedge clock) begin
    if (go) ___pipe0_c <= a * b;
    if (v1) ___pipe1_c <= ___pipe0_c;
    if (v2) c <= ___pipe1_c;
  end
endmodule

module cond_pipe_one_chain(input clock, input start, input [7:0] a, input [7:0] b,
                           output [15:0] o, output ov);
  reg start_v1, start_v2, start_v3;  // the token valid, one bit per stage
  initial begin
    start_v1 = 1'b0;
    start_v2 = 1'b0;
    start_v3 = 1'b0;
  end
  wire [15:0] c;
  mul r(.a(a), .b(b), .c(c), .go(start), .clock(clock), .v1(start_v1), .v2(start_v2));
  always @(posedge clock) begin
    start_v1 <= start;
    start_v2 <= start_v1;
    start_v3 <= start_v2;
  end
  assign o  = start_v3 ? c : 16'd0;
  assign ov = start_v3;
endmodule
