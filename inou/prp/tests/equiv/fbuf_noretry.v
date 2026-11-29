// The circuit LiveHD generates for fbuf_noretry.prp: the fluid stage folds to
// one payload register and its valid (no shadow entry), as a pipe stage.
module fbuf_noretry(input clock, input reset,
                    input  [7:0]  a, input  a_valid, output a_retry,
                    output [15:0] s, output s_valid, input  s_retry);
  reg [7:0]  t_q;
  reg        t_valid;
  reg [15:0] total;

  // Stage 0 reads a and writes t and s. The flop never holds a second token,
  // so it takes every token stage 0 commits outside reset (fflop.v: dinRetry = shadowValid
  // or reset, with shadowValid always 0).
  assign s       = total;
  assign s_valid = a_valid & !reset;
  assign a_retry = s_retry | reset;

  always @(posedge clock) begin
    if (a_valid & !s_retry) t_q <= a;     // subtask H: the payload loads only with a token
    if (reset) begin
      t_valid <= 1'b0;
      total   <= 16'd0;
    end else begin
      t_valid <= a_valid & !s_retry;        // stage 0 commits
      if (t_valid) total <= total + t_q;    // stage 1 commits whenever t is there
    end
  end
endmodule
