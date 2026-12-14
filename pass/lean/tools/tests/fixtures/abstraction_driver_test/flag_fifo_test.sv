// abstraction_driver_test.sh: fifo2_test with a redundant flag: `nonempty_q` (set by a push, cleared by a
// pop that empties the buffer) drives empty_o instead of the count. The storage templates give the
// map and the pointer invariant, not the flag's relation to the count, so Houdini drops the
// refinement conjunct (a counterexample to induction has the flag set at count 0); the repair must
// find the missing fact among the guarded constants the cheap oracle mines.
module flag_fifo_test (input clk_i, input rst_ni, input push_i, input [3:0] data_i, output full_o,
             input pop_i, output empty_o, output [3:0] data_o);
  reg [3:0] mem_q [2];
  reg read_pointer_q, write_pointer_q;
  reg [1:0] status_cnt_q;
  reg nonempty_q;
  wire push = push_i && !full_o, pop = pop_i && !empty_o;
  assign full_o = status_cnt_q == 2'd2;
  assign empty_o = !nonempty_q;
  assign data_o = mem_q[read_pointer_q];
  always @(posedge clk_i or negedge rst_ni) begin
    if (!rst_ni) begin
      read_pointer_q <= 1'b0; write_pointer_q <= 1'b0; status_cnt_q <= 2'd0; nonempty_q <= 1'b0;
      mem_q[0] <= 4'd0; mem_q[1] <= 4'd0;
    end else begin
      if (push) begin mem_q[write_pointer_q] <= data_i; write_pointer_q <= write_pointer_q + 1'b1; end
      if (pop) read_pointer_q <= read_pointer_q + 1'b1;
      status_cnt_q <= status_cnt_q + {1'b0, push} - {1'b0, pop};
      if (push) nonempty_q <= 1'b1;
      else if (pop && status_cnt_q == 2'd1) nonempty_q <= 1'b0;
    end
  end
endmodule
