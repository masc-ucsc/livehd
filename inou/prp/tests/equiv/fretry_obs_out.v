// fretry_obs_out.prp: p_valid = b_valid (not b_valid && !p_retry).
module fretry_obs_out(input  [7:0] b, input b_valid, output b_retry,
                      output [7:0] p, output p_valid, input p_retry);
  assign p       = p_retry ? 8'bx : b;  // not written while retried: a don't-care payload
  assign p_valid = b_valid;
  assign b_retry = p_retry;
endmodule
