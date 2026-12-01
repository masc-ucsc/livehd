// fretry_pass.prp: both retries are the output's, whatever the valids.
module fretry_pass(input  [7:0] a, input a_valid, output a_retry,
                   input  [7:0] b, input b_valid, output b_retry,
                   output [7:0] o, output o_valid, input o_retry);
  assign o       = a_valid ? a : b_valid ? b : 8'bx;  // no token: a don't-care payload
  assign o_valid = a_valid || b_valid;
  assign a_retry = o_retry;
  assign b_retry = o_retry;
endmodule
