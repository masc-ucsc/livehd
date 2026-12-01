// fretry_obs_call.prp: a_retry = o_retry; b is retried when a wins.
module fretry_obs_call(input  [7:0] a, input a_valid, output a_retry,
                       input  [8:0] b, input b_valid, output b_retry,
                       output [8:0] o, output o_valid, input o_retry);
  assign o       = a_valid ? {1'b0, a} + 9'd1 : b_valid ? b : 9'bx;  // no token: a don't-care payload
  assign o_valid = a_valid || b_valid;
  assign a_retry = o_retry;
  assign b_retry = a_valid || o_retry;
endmodule
