// :test: warning
// :warning: clock input .clk. of .vmuc_sub. is unconnected.*memory .mem. of .vmuc_sub.*idled
// :verilog_re: \.wr_enable_0\(1'h0\)
// :verilog_re: \.wr_enable_0\(we\)
// User ruling 2026-12-04: a memory port whose clock is UNCONNECTED (`.clk()`)
// never commits either: a warning naming the memory, and the port is idled.
module vmuc_sub(input clk, input we, input [1:0] wa, input [7:0] wd, input [1:0] ra, output [7:0] q);
  reg [7:0] mem[0:3];
  always @(posedge clk) if (we) mem[wa] <= wd;
  assign q = mem[ra];
endmodule

module const_clock_mem_unconnected_warn(input clk, input we, input [1:0] wa, input [7:0] wd, input [1:0] ra, output [7:0] q1, output [7:0] q2);
  vmuc_sub u1(.clk(), .we(we), .wa(wa), .wd(wd), .ra(ra), .q(q1));
  vmuc_sub u2(.clk(clk), .we(we), .wa(wa), .wd(wd), .ra(ra), .q(q2));
endmodule
