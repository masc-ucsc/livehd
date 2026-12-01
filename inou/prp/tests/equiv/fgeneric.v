// The handshake of fgeneric.prp: one stage joins both callee results and
// writes both outputs (abort = !a_valid || !b_valid || r_retry || s_retry).
// Each output's valid leaves out its own retry and each input's retry its
// own valid (decision Q9).
module fgeneric(input  [7:0] a, input  a_valid, output a_retry,
                input  [3:0] b, input  b_valid, output b_retry,
                output [7:0] r, output r_valid, input  r_retry,
                output [3:0] s, output s_valid, input  s_retry);
  assign r       = a;
  assign s       = b;
  assign r_valid = a_valid && b_valid && !s_retry;
  assign s_valid = a_valid && b_valid && !r_retry;
  assign a_retry = !b_valid || r_retry || s_retry;
  assign b_retry = !a_valid || r_retry || s_retry;
endmodule
