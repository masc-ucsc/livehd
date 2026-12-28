// Golden for state_window_delay.prp: bedrock br_delay (Width=8, NumStages=4).
module state_window_delay (
    input  logic            clk,
    input  logic            rst,
    input  logic [7:0]      in,
    output logic [7:0]      out,
    output logic [4:0][7:0] out_stages
);
  logic [39:0] stages;  // nothing reads the low byte, a registered copy of the input
  always_ff @(posedge clk) begin
    if (rst) stages <= 40'd0;
    else stages <= {stages[31:8], in, in};
  end
  assign out        = stages[39:32];
  assign out_stages = {stages[39:8], in};
endmodule
