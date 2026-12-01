// cond_pipe_own_clear.v: the pipe keeps its own token chain (valid_v1,
// valid_v2), emptied by its clear, beside the caller's result valid chain
// (go_v1..go_v3). Power-on empty: neither unit has a reset. The pipe's
// activation port is named act (the Pyrope pipe has the minted __valid; a
// Verilog port spelled __valid would read back as the activation in the
// v2prp2v round trip).
module mx(input clr, input [7:0] a, output reg [7:0] c, input act, input clock);
  reg valid_v1, valid_v2;
  reg [7:0] ___pipe0_c, ___pipe1_c;  // payload, stages 1 and 2
  initial begin
    valid_v1 = 1'b0;
    valid_v2 = 1'b0;
  end
  always @(posedge clock) begin
    valid_v1 <= act & !clr;
    valid_v2 <= valid_v1 & !clr;
    if (act) ___pipe0_c <= a ^ 8'd5;
    if (valid_v1) ___pipe1_c <= ___pipe0_c;
    if (valid_v2) c <= ___pipe1_c;
  end
endmodule

module cond_pipe_own_clear(input clock, input go, input fl, input [7:0] a,
                           output [7:0] o, output ov);
  reg go_v1, go_v2, go_v3;  // the caller's result valid
  initial begin
    go_v1 = 1'b0;
    go_v2 = 1'b0;
    go_v3 = 1'b0;
  end
  wire [7:0] c;
  mx r(.clr(fl), .a(a), .c(c), .act(go), .clock(clock));
  always @(posedge clock) begin
    go_v1 <= go;
    go_v2 <= go_v1;
    go_v3 <= go_v2;
  end
  assign o  = go_v3 ? c : 8'd0;
  assign ov = go_v3;
endmodule
