// :test: error
// :error: each of its processes writes
// The value that one process leaves in a memory must not replace what another process writes.
module blocking_array_multiple_writers(input logic clk, en, input logic [11:0] a, input logic [1:0] d, output wire [1:0] q);
  logic [1:0] mem[4096];
  always @(posedge clk) if (en) mem[a] = d;
  always @(posedge clk) if (!en) mem[~a] = d;
  assign q = mem[a];
endmodule
