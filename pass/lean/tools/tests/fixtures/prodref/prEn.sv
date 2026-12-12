// prodref toy: an end spec that keeps only the low 3 bits of each word and presents the top bit
// as 0. The product refines it only when every word entering has its top bit 0 (a guard, `rok`).
module prEn(input clk, input sel, input [2:0] lo, input hi, output ok_push, output ok_pop,
            output [2:0] lo_o, output hi_o);
  reg [1:0] cnt;
  reg [2:0] lo0, lo1;
  assign ok_push = cnt < 2'd2;
  assign ok_pop = cnt != 2'd0;
  assign lo_o = lo0;
  assign hi_o = 1'b0;
  always @(posedge clk) begin
    if (!sel) begin
      if (cnt == 2'd0) begin lo0 <= lo; cnt <= 2'd1; end
      else if (cnt == 2'd1) begin lo1 <= lo; cnt <= 2'd2; end
    end else if (cnt != 2'd0) begin
      lo0 <= lo1; lo1 <= 3'd0; cnt <= cnt - 2'd1;
    end
  end
endmodule
