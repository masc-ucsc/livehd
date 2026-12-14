// abstraction_driver_test.sh: the cheap oracle's protocol-respecting master. A slave takes one
// request (`a`: a length and an id) at a time, then len+1 beats (`d`), the last with d_last. Its
// output `ok` is a monitor of the master's rules: a valid not yet accepted stays 1 with the same
// payload (both channels), and a beat that fires has d_last exactly on the request's last beat.
// Random inputs break the rules within a few cycles; the master (abs_sim.py --master) keeps them.
module burst_slave_test (input clk_i, input rst_ni,
             input a_valid, output a_ready, input [1:0] a_len, input [3:0] a_id,
             input d_valid, output d_ready, input d_last, input [7:0] d_data, output ok);
  reg busy_q; reg [1:0] left_q;
  reg a_wait_q, d_wait_q; reg [5:0] a_pl_q; reg [8:0] d_pl_q;
  assign a_ready = !busy_q;
  assign d_ready = busy_q;
  wire a_fire = a_valid && a_ready, d_fire = d_valid && d_ready;
  assign ok = (!a_wait_q || (a_valid && {a_len, a_id} == a_pl_q))
           && (!d_wait_q || (d_valid && {d_last, d_data} == d_pl_q))
           && (!d_fire || (d_last == (left_q == 2'd0)));
  always @(posedge clk_i or negedge rst_ni) begin
    if (!rst_ni) begin
      busy_q <= 1'b0; left_q <= 2'd0; a_wait_q <= 1'b0; d_wait_q <= 1'b0; a_pl_q <= 6'd0; d_pl_q <= 9'd0;
    end else begin
      if (a_fire) begin busy_q <= 1'b1; left_q <= a_len; end
      else if (d_fire) begin
        if (left_q == 2'd0) busy_q <= 1'b0;
        else left_q <= left_q - 2'd1;
      end
      a_wait_q <= a_valid && !a_ready; a_pl_q <= {a_len, a_id};
      d_wait_q <= d_valid && !d_ready; d_pl_q <= {d_last, d_data};
    end
  end
endmodule
