// The child does not learn which bits of `d` are released, so its casez can take another arm than in Verilog.
// :code: release-wildcard
// :warning: a bit that can be released reaches a wildcard comparison, which takes it as unknown
module decoder(input [1:0] d, output reg q);
  always @* casez (d)
    2'b0?: q = 1'b1;
    default: q = 1'b0;
  endcase
endmodule
module child_wildcard(input [1:0] a, input e, output y);
  wire [1:0] n = e ? a : 2'bz;
  decoder u(n, y);
endmodule
