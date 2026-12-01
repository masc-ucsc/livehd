// fretry_obs.prp: a_retry = o_retry (not !(a_valid && !o_retry)).
module fretry_obs(input  [7:0] a, input a_valid, output a_retry,
                  output [7:0] o, output o_valid, input o_retry);
  assign o       = a_valid ? a : 8'bx;  // no token: a don't-care payload
  assign o_valid = a_valid;
  assign a_retry = o_retry;
endmodule
