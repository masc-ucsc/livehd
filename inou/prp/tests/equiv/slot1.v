module slot1(input clock, input reset, input push, input pop,
             input [7:0] d, output [7:0] q, output full);
  reg       slot_valid;
  reg [7:0] slot;               // payload: never reset
  always @(posedge clock) begin
    if (reset)     slot_valid <= 1'b0;
    else if (push) slot_valid <= 1'b1;
    else if (pop)  slot_valid <= 1'b0;
    if (push) slot <= d;
  end
  assign full = slot_valid;
  assign q    = slot_valid ? slot : 8'd0;
endmodule
