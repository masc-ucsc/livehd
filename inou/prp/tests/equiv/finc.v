// The handshake LiveHD generates for finc.prp (todo/pyrope/3f-fluid.html).
// a_retry = abort = !a_valid || r_retry (decision Q9: retry is independent of
// valid, so it may be asserted with no token present, as !ready is; the
// page's first draft wrote r_retry alone, which is the same whenever a token
// is present).
module finc(input  [7:0] a, input  a_valid, output a_retry,
            output [8:0] r, output r_valid, input  r_retry);
  assign r       = a + 1;
  assign r_valid = a_valid;
  assign a_retry = !a_valid || r_retry;
endmodule
