// Two pipeline registers: reset or kill > hold > advance. The registers are
// named as the stages of `s`.
module stage_hold(input clock, input reset, input v,
                  input [3:0] \d.id , input [2:0] \d.sub.tag , input signed [4:0] \d.sub.neg , input [3:0] \d.ways ,
                  input hold, input kill,
                  output ov, output [3:0] id, output [2:0] tag, output signed [4:0] neg, output [1:0] way);
  reg              ___pipe0_s_valid, s_valid;
  reg        [3:0] \___pipe0_s.id , \s.id ;
  reg        [2:0] \___pipe0_s.sub.tag , \s.sub.tag ;
  reg signed [4:0] \___pipe0_s.sub.neg , \s.sub.neg ;
  reg        [3:0] \___pipe0_s.ways , \s.ways ;
  always @(posedge clock) begin
    if (reset | kill) begin
      ___pipe0_s_valid <= 1'b0;
      s_valid          <= 1'b0;
    end else if (!hold) begin
      ___pipe0_s_valid <= v;
      s_valid          <= ___pipe0_s_valid;
    end
    if (!hold) begin
      \___pipe0_s.id      <= \d.id ;
      \___pipe0_s.sub.tag <= \d.sub.tag ;
      \___pipe0_s.sub.neg <= \d.sub.neg ;
      \___pipe0_s.ways    <= \d.ways ;
      \s.id      <= \___pipe0_s.id ;
      \s.sub.tag <= \___pipe0_s.sub.tag ;
      \s.sub.neg <= \___pipe0_s.sub.neg ;
      \s.ways    <= \___pipe0_s.ways ;
    end
  end
  assign ov  = s_valid;
  assign id  = s_valid ? \s.id : 4'd0;
  assign tag = s_valid ? \s.sub.tag : 3'd0;
  assign neg = s_valid ? \s.sub.neg : 5'sd0;
  assign way = s_valid ? \s.ways [3:2] : 2'd0;
endmodule
