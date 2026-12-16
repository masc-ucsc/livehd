// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// With no selected request, late must reach both the data observer and the
// gate of the four lanes. A higher request overrides all earlier decisions.
module clock_gate_priority(
    input clk, rst, early, late,
    input [15:0] request, decision,
    input [3:0] lane,
    input [31:0] d,
    output [31:0] q,
    output reg observed);
  reg [15:0] req, value;
  reg ready;
  wire [16:0] permit;
  assign permit[0] = late;
  for (genvar i = 0; i < 16; i = i + 1) begin
    assign permit[i+1] = req[i] ? value[i] : permit[i];
  end
  wire open_bank = ready & permit[16];
  always @(posedge clk) begin
    req <= request;
    value <= decision;
    ready <= early;
    observed <= open_bank;
  end
  reg [7:0] q0, q1, q2, q3;
  always @(posedge clk) begin
    if (rst) begin
      q0 <= 0;
      q1 <= 0;
      q2 <= 0;
      q3 <= 0;
    end else begin
      if (open_bank & lane[0]) q0 <= d[7:0];
      if (open_bank & lane[1]) q1 <= d[15:8];
      if (open_bank & lane[2]) q2 <= d[23:16];
      if (open_bank & lane[3]) q3 <= d[31:24];
    end
  end
  assign q = {q3, q2, q1, q0};
endmodule
