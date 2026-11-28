module empty_tuple_copy(input clock, input reset, input push, input sel,
                        input [3:0] \x.v , input [3:0] \x.taken ,
                        output f1, output f2, output f3, output [3:0] s1, output [3:0] s3);
  // One flop per tuple leaf, named by the dotted path; the valid flops are
  // `<reg>_valid`. Payloads have no reset.
  reg       r1_valid, r2_valid, r3_valid;
  reg [3:0] \r1.v , \r1.taken , \r2.a , \r2.b , \r3.v , \r3.taken ;
  always @(posedge clock) begin
    if (reset) begin
      r1_valid <= 1'b0;
      r2_valid <= 1'b0;
      r3_valid <= 1'b0;
    end else begin
      if (push) r1_valid <= 1'b1;
      r2_valid <= sel;
      if (push) r3_valid <= 1'b1;
    end
    if (push) begin
      \r1.v      <= \x.v ;
      \r1.taken  <= \x.taken ;
      \r3.v      <= \x.taken ;
      \r3.taken  <= \x.v ;
    end
    \r2.a  <= \x.v ;
    \r2.b  <= \x.taken ;
  end
  assign f1 = r1_valid;
  assign f2 = r2_valid;
  assign f3 = r3_valid;
  assign s1 = \r1.v ;
  assign s3 = \r3.v ;
endmodule
