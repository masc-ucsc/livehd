module empty_reg_loop(input clock, input reset, input [1:0] push, input [1:0] pop, input [7:0] d,
                      output [1:0] full, output [7:0] q);
  reg       slot__li0_valid, slot__li1_valid;
  reg [7:0] slot__li0, slot__li1;   // payloads: never reset
  always @(posedge clock) begin
    if (reset)        slot__li0_valid <= 1'b0;
    else if (push[0]) slot__li0_valid <= 1'b1;
    else if (pop[0])  slot__li0_valid <= 1'b0;
    if (reset)        slot__li1_valid <= 1'b0;
    else if (push[1]) slot__li1_valid <= 1'b1;
    else if (pop[1])  slot__li1_valid <= 1'b0;
    if (push[0]) slot__li0 <= d;
    if (push[1]) slot__li1 <= d;
  end
  assign full = {slot__li1_valid, slot__li0_valid};
  assign q    = slot__li0 ^ slot__li1;
endmodule
