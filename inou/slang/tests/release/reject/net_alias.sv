// :code: unsupported-member
// :message: alias|NetAlias
module net_alias(input [3:0] a, output [3:0] y);
  wire [3:0] n;
  alias n = y;
  assign n = a;
endmodule
