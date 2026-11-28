// The handshake LiveHD generates for fadd.prp (todo/pyrope/3f-fluid.html).
// The page's draft had s_valid = !abort, which reads s_retry; the valid of an
// output excludes its own retry (3f-fluid semantic cleanup; the fire,
// s_valid && !s_retry, is the same either way). a_retry/b_retry follow
// decision Q9 (abort or not read, independent of valid).
module fadd(input  [7:0] a, input  a_valid, output a_retry,
            input  [7:0] b, input  b_valid, output b_retry,
            output [8:0] s, output s_valid, input  s_retry);
  wire abort = !a_valid || !b_valid || s_retry;
  assign s       = a + b;
  assign s_valid = a_valid && b_valid;
  assign a_retry = abort;
  assign b_retry = abort;
endmodule
