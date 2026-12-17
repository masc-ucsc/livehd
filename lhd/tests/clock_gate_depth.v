// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// All requests may be active together. The last assignment wins.
module clock_gate_depth(input clk, input start, input [99:0] request, decision,
                        input [31:0] d, output reg [31:0] q);
  reg [99:0] req, value;
  reg initial_enable, permit;

  always @* begin
    permit = initial_enable;
    for (integer i = 0; i < 100; i = i + 1)
      if (req[i]) permit = value[i];
  end

  always @(posedge clk) begin
    req <= request;
    value <= decision;
    initial_enable <= start;
    if (permit) q <= d;
  end
endmodule
