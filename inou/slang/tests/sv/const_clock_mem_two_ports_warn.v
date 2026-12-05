// :test: warning
// :warning: clock input .clk. of .cmtp_sub. is bound to a constant, but it clocks memory .mem. \(port 1\) of .cmtp_sub.*idled
// :verilog_re: \.wr_enable_1\(1'h0\)
// User ruling 2026-12-04: a memory port whose enable the call holds at 0 is
// idle and its clock does not matter (no warning for port 0). Write port 1
// still writes on a constant clock: it is the port the warning names, and it
// is idled too.
module cmtp_sub(input clk, input we0, input we1, input [1:0] wa0, input [1:0] wa1, input [7:0] wd0,
                input [7:0] wd1, input [1:0] ra, output [7:0] q);
  reg [7:0] mem[0:3];
  always @(posedge clk) begin
    if (we0) mem[wa0] <= wd0;
    if (we1) mem[wa1] <= wd1;
  end
  assign q = mem[ra];
endmodule

module const_clock_mem_two_ports_warn(input we, input [1:0] wa0, input [1:0] wa1, input [7:0] wd0,
                                        input [7:0] wd1, input [1:0] ra, output [7:0] q);
  cmtp_sub u1(.clk(1'b0), .we0(1'b0), .we1(we), .wa0(wa0), .wa1(wa1), .wd0(wd0), .wd1(wd1), .ra(ra), .q(q));
endmodule
