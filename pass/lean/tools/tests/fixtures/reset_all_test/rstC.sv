// The reset toy with storage (tests/reset_all_test.sh): the counter c resets asynchronously, active
// low, on rst_ni; the word m has no reset (a memory word: any value at power-on, kept across a reset).
module rstC(input clk, input rst_ni, input go, input [2:0] x, output [2:0] q, output [2:0] m_o);
  reg [2:0] c, m;
  always @(posedge clk or negedge rst_ni) begin
    if (!rst_ni) c <= 3'd0;
    else if (go) c <= c + 3'd1;
  end
  always @(posedge clk) if (go) m <= m ^ x;
  assign q = c;
  assign m_o = m;
endmodule
