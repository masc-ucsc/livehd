module empty_tuple_unread_copy(input clock, input reset, input [3:0] a, input [3:0] b,
                               output [3:0] o, output ro, output w);
  // One flop per tuple leaf, named by the dotted path; no valid flop.
  reg [3:0] \second.v , \second.taken , \third.v , \third.taken ;
  always @(posedge clock) begin
    \second.v      <= a;
    \second.taken  <= b;
    \third.v       <= \second.v ;
    \third.taken   <= \second.taken ;
  end
  assign o  = \third.v  ^ \third.taken ;
  assign ro = reset;
  assign w  = 1'b1;
endmodule
