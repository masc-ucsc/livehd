// The handshake LiveHD generates for finc.prp.
// a_retry = r_retry: an input's retry never depends
// on its own valid (abort_without_a or not read_a); with no token present it
// changes nothing, as !ready does not.
module finc(input  [7:0] a, input  a_valid, output a_retry,
            output [8:0] r, output r_valid, input  r_retry);
  assign r       = a + 1;
  assign r_valid = a_valid;
  assign a_retry = r_retry;
endmodule
