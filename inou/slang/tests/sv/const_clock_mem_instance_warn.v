// :test: warning
// :warning: clock input .clk. of .vmcc_sub. is bound to a constant.*memory .mem. of .vmcc_sub.*idled
// :verilog_re: \.wr_enable_0\(1'h0\)
// :verilog_re: \.wr_enable_0\(we\)
// User ruling 2026-12-04: a memory port whose clock is constant never commits:
// a warning naming the memory, and the port is idled (its enable is held at
// 0) in the copy of vmcc_sub that `u1` gets. `u1` ties the memory's write
// clock to 1'b0; `u2` keeps writing.
module vmcc_sub(input clk, input we, input [1:0] wa, input [7:0] wd, input [1:0] ra, output [7:0] q);
  reg [7:0] mem[0:3];
  always @(posedge clk) if (we) mem[wa] <= wd;
  assign q = mem[ra];
endmodule

module const_clock_mem_instance_warn(input clk, input we, input [1:0] wa, input [7:0] wd, input [1:0] ra, output [7:0] q1, output [7:0] q2);
  vmcc_sub u1(.clk(1'b0), .we(we), .wa(wa), .wd(wd), .ra(ra), .q(q1));
  vmcc_sub u2(.clk(clk), .we(we), .wa(wa), .wd(wd), .ra(ra), .q(q2));
endmodule
