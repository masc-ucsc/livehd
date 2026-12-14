// abstraction_driver_test.sh: fifo2_test's mutant that pops the NEWEST entry (a stack of two): data is
// unchanged and the capacity is 2, but the order is not FIFO. The driver's faithful search must
// refute `ord` with a real trace and keep `bag`.
module lifo2_test (input clk_i, input rst_ni, input push_i, input [3:0] data_i, output full_o,
                  input pop_i, output empty_o, output [3:0] data_o);
  reg [3:0] mem_q [2];
  reg read_pointer_q, write_pointer_q;
  reg [1:0] status_cnt_q;
  wire push = push_i && !full_o, pop = pop_i && !empty_o;
  assign full_o = status_cnt_q == 2'd2;
  assign empty_o = status_cnt_q == 2'd0;
  assign data_o = mem_q[write_pointer_q - 1'b1];
  always @(posedge clk_i or negedge rst_ni) begin
    if (!rst_ni) begin
      read_pointer_q <= 1'b0; write_pointer_q <= 1'b0; status_cnt_q <= 2'd0;
      mem_q[0] <= 4'd0; mem_q[1] <= 4'd0;
    end else begin
      if (push && !pop) begin mem_q[write_pointer_q] <= data_i; write_pointer_q <= write_pointer_q + 1'b1; end
      else if (pop && !push) write_pointer_q <= write_pointer_q - 1'b1;
      else if (push && pop) mem_q[write_pointer_q - 1'b1] <= data_i;
      status_cnt_q <= status_cnt_q + {1'b0, push} - {1'b0, pop};
    end
  end
endmodule
