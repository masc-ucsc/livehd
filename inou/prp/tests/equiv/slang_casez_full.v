// A casez that covers every selector value but has no default (the
// leading-one encoder of mascrtl fp_lead0.v). The reader inferred a latch for
// y (synth then mapped a real one); a complete casez is combinational.
module slang_casez_full(input [2:0] d, output reg [3:0] y);
  always @(*) begin
    casez (d)
      3'b1??: y = 4'd1;
      3'b01?: y = 4'd2;
      3'b001: y = 4'd3;
      3'b000: y = 4'd4;
    endcase
  end
endmodule
