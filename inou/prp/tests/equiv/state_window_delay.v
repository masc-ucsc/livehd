// Golden for state_window_delay.prp: bedrock br_delay (Width=8, NumStages=4).
module state_window_delay (
    input  logic            clk,
    input  logic            rst,
    input  logic [7:0]      in,
    output logic [7:0]      out,
    output logic [4:0][7:0] out_stages
);
  logic [4:0][7:0] stages;  // nothing reads stages[0], a registered copy of the input
  always_ff @(posedge clk) begin
    if (rst) stages <= 40'd0;
    else stages <= {stages[3:1], in, in};
  end
  assign out        = stages[4];
  assign out_stages = {stages[4:1], in};
endmodule
