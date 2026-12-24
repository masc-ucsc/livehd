// `r__li<i>` is the register of iteration i.
module reg_loop_enable_expr(input clock, input reset, input [1:0] hold, input [3:0] \m.id , input [2:0] \m.way ,
                            output [3:0] id, output [2:0] way);
  reg [3:0] \r__li0.id , \r__li1.id ;
  reg [2:0] \r__li0.way , \r__li1.way ;
  always @(posedge clock) begin
    if (reset) begin
      \r__li0.id  <= 4'd0;
      \r__li0.way <= 3'd0;
      \r__li1.id  <= 4'd0;
      \r__li1.way <= 3'd0;
    end else begin
      if (!hold[0]) begin
        \r__li0.id  <= \m.id ;
        \r__li0.way <= \m.way ;
      end
      if (!hold[1]) begin
        \r__li1.id  <= \r__li0.id ;
        \r__li1.way <= \r__li0.way ;
      end
    end
  end
  assign id  = \r__li1.id ;
  assign way = \r__li1.way ;
endmodule
