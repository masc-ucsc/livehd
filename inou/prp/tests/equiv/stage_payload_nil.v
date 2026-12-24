module stage_payload_nil(input clock, input v, input [3:0] \m.id , input [2:0] \m.way ,
                         output ov, output [3:0] id, output [2:0] way);
  reg       v_v1 = 1'b0;  // no reset: power-on empty
  reg [3:0] \s.id ;
  reg [2:0] \s.way ;
  always @(posedge clock) begin
    v_v1   <= v;
    \s.id  <= \m.id ;
    \s.way <= \m.way ;
  end
  assign ov  = v_v1;
  assign id  = v_v1 ? \s.id : 4'd0;
  assign way = v_v1 ? \s.way : 3'd0;
endmodule
