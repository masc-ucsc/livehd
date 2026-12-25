// `rst | flush` lowers as plain data; `por_n` is a reset too, and does not hide it.
module design_assert_reset_data(input clk, input por_n, input rst, input flush, input [7:0] d, output logic [7:0] q, output logic [7:0] p, output logic started);
  always_ff @(posedge clk or negedge por_n) if (!por_n) p <= 0; else p <= d;
  always_ff @(posedge clk) if (rst | flush) q <= 0; else q <= d;
  always_ff @(posedge clk) assert (d != 8'd9);
  always_ff @(posedge clk) if (!rst) started <= 1; else started <= d[0];  // no active-low reset
endmodule

// The only state that `rst` resets is a memory.
module design_assert_reset_memory(input clk, input por_n, input rst, input flush, input [7:0] d, output logic [7:0] q, output logic [7:0] p);
  logic [7:0] mem[4];
  always_ff @(posedge clk or negedge por_n) if (!por_n) p <= 0; else p <= d;
  always_ff @(posedge clk) if (rst) begin for (int i = 0; i < 4; i++) mem[i] <= 0; end else if (!flush) mem[d[1:0]] <= d;
  assign q = mem[d[3:2]];
  always_ff @(posedge clk) assert (d != 8'd9);
endmodule

// `rst` is not the first condition.
module design_assert_reset_second(input clk, input por_n, input rst, input flush, input [7:0] d, output logic [7:0] q, output logic [7:0] p);
  always_ff @(posedge clk or negedge por_n) if (!por_n) p <= 0; else p <= d;
  always_ff @(posedge clk) if (flush) q <= 0; else if (rst) q <= 3; else if (d[7]) q <= d;
  always_ff @(posedge clk) assert (d != 8'd9);
endmodule
