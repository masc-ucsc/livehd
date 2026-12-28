// Golden for state_window_valid_next_mut.prp (the CORRECT golden): bedrock br_delay_valid_next
// (Width=4, NumStages=1). stage[7:4] loads only while stage_valid_next[1] is set.
module state_window_valid_next_mut (
    input  logic            clk,
    input  logic            rst,
    input  logic            in_valid_next,
    input  logic [3:0]      in,
    output logic            out_valid_next,
    output logic [3:0]      out,
    output logic [1:0]      out_valid_next_stages,
    output logic [1:0][3:0] out_stages
);
  // Nothing reads the low half of either register, a registered copy of the input.
  logic [1:0] stage_valid_next;
  logic [7:0] stage;
  always_ff @(posedge clk) begin
    if (rst) stage_valid_next <= 2'd0;
    else stage_valid_next <= {in_valid_next, in_valid_next};
  end
  always_ff @(posedge clk) begin
    if (stage_valid_next[1]) stage <= {in, in};
  end
  assign out_valid_next        = stage_valid_next[1];
  assign out                   = stage[7:4];
  assign out_valid_next_stages = {stage_valid_next[1], in_valid_next};
  assign out_stages            = {stage[7:4], in};
endmodule
