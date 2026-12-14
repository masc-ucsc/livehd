// prodref toy, a WRONG end spec (a LIFO: pop presents the newest word): otherwise the two-place FIFO of 4-bit words. `push` (sel 0): allowed when not
// full, its response words are the word; `pop` (sel 1): allowed when not empty, presents the oldest
// word. Entries at and above the count are 0.
module prE2m(input clk, input sel, input [2:0] lo, input hi, output ok_push, output ok_pop,
            output [2:0] lo_o, output hi_o);
  reg [1:0] cnt;
  reg [2:0] lo0, lo1;
  reg hi0, hi1;
  assign ok_push = cnt < 2'd2;
  assign ok_pop = cnt != 2'd0;
  assign lo_o = cnt == 2'd2 ? lo1 : lo0;  // MUTANT: pop presents the newest word (a LIFO)
  assign hi_o = cnt == 2'd2 ? hi1 : hi0;
  always @(posedge clk) begin
    if (!sel) begin
      if (cnt == 2'd0) begin lo0 <= lo; hi0 <= hi; cnt <= 2'd1; end
      else if (cnt == 2'd1) begin lo1 <= lo; hi1 <= hi; cnt <= 2'd2; end
    end else if (cnt != 2'd0) begin
      lo0 <= lo1; hi0 <= hi1; lo1 <= 3'd0; hi1 <= 1'b0; cnt <= cnt - 2'd1;
    end
  end
endmodule
