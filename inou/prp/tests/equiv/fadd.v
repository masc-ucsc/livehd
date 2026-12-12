// The handshake LiveHD generates for fadd.prp.
// The page's draft had s_valid = !abort, which reads s_retry; the valid of an
// output excludes its own retry (the fire,
// s_valid && !s_retry, is the same either way). a_retry/b_retry follow
// An input's retry leaves out its own valid
// (abort_without_i or not read_i), so a join holds one input on the other's
// missing valid or the output's retry.
module fadd(input  [7:0] a, input  a_valid, output a_retry,
            input  [7:0] b, input  b_valid, output b_retry,
            output [8:0] s, output s_valid, input  s_retry);
  assign s       = a + b;
  assign s_valid = a_valid && b_valid;
  assign a_retry = !b_valid || s_retry;
  assign b_retry = !a_valid || s_retry;
endmodule
