// Nothing drives `d`, and a released bit matches every item of a casez.
// :code: release-wildcard
// :warning: a bit that can be released reaches a wildcard comparison, which takes it as unknown
module decoder(input [1:0] d, output reg q);
  always @* casez (d)
    2'b0?: q = 1'b1;
    default: q = 1'b0;
  endcase
endmodule
module open_wildcard(output y);
  decoder u(.q(y));
endmodule
