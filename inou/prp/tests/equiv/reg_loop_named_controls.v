// `r__li<i>` and `t__li<i>` are the register and the stage of iteration i.
module reg_loop_named_controls(input clock, input reset, input v, input [7:0] a, input [2:0] hold, input [2:0] kill,
                               output [7:0] o, output [2:0] sv, output [7:0] so);
  reg [7:0] r__li0, r__li1, r__li2;
  reg [7:0] t__li0, t__li1, t__li2;
  reg       t__li0_valid, t__li1_valid, t__li2_valid;
  always @(posedge clock) begin
    if (reset | kill[0]) begin r__li0 <= 0; t__li0_valid <= 0; end
    else if (!hold[0])   begin r__li0 <= a; t__li0_valid <= v; end
    if (reset | kill[1]) begin r__li1 <= 0; t__li1_valid <= 0; end
    else if (!hold[1])   begin r__li1 <= r__li0; t__li1_valid <= t__li0_valid; end
    if (reset | kill[2]) begin r__li2 <= 0; t__li2_valid <= 0; end
    else if (!hold[2])   begin r__li2 <= r__li1; t__li2_valid <= t__li1_valid; end
    if (!hold[0]) t__li0 <= a;
    if (!hold[1]) t__li1 <= t__li0;
    if (!hold[2]) t__li2 <= t__li1;
  end
  assign o  = r__li2;
  assign sv = {t__li2_valid, t__li1_valid, t__li0_valid};
  assign so = t__li2_valid ? t__li2 : 8'd0;
endmodule
