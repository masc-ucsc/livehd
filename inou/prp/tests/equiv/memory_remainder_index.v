module memory_remainder_index(
    input clock, input [2:0] i, input [2:0] w, input we, input [7:0] d, input next,
    output [7:0] o0, output [7:0] o1, output [7:0] o3, output [7:0] either);
  reg [7:0] mem[0:4];
  wire [3:0] wide = {1'b0, i};
  wire [3:0] s0 = wide % 4'd5;
  wire [3:0] s1 = (wide + 4'd1) % 4'd5;
  wire [3:0] s3 = (wide + 4'd3) % 4'd5;
  wire [3:0] ws = {1'b0, w} % 4'd5;
  assign o0 = mem[s0[2:0]];
  assign o1 = mem[s1[2:0]];
  assign o3 = mem[s3[2:0]];
  assign either = next ? o1 : o0;
  always @(posedge clock) if (we) mem[ws[2:0]] <= d;
endmodule
