// Four separately elaborated tile modules with distinct baked-in constants and
// an extra debug cone in tile 0. Constant-parameterized kernel deduplication
// and divergence-isolating cuts let the shared tile cones compile once.
module near_dup_tile_0(input clk, input [15:0] x, output [15:0] y, output [15:0] dbg);
  reg [15:0] s0 = 0, s1 = 0, s2 = 0, s3 = 0, dbg_acc = 0;
  always @(posedge clk) begin
    s0      <= ((s0 + x) ^ 16'h1001) + 16'd0;
    s1      <= ((s1 ^ s0) + (x & 16'h10f0)) ^ 16'h0101;
    dbg_acc <= (dbg_acc + (x ^ s0)) ^ 16'hbeef;
    s2      <= ((s2 + s1) ^ (x + 16'h1100)) + 16'd5;
    s3      <= ((s3 ^ s2) + (s0 ^ 16'h100f)) ^ 16'h00aa;
  end
  assign y   = s2 ^ s3;
  assign dbg = dbg_acc;
endmodule

module near_dup_tile_1(input clk, input [15:0] x, output [15:0] y);
  reg [15:0] s0 = 0, s1 = 0, s2 = 0, s3 = 0;
  always @(posedge clk) begin
    s0 <= ((s0 + x) ^ 16'h2002) + 16'd1;
    s1 <= ((s1 ^ s0) + (x & 16'h20f0)) ^ 16'h0202;
    s2 <= ((s2 + s1) ^ (x + 16'h2200)) + 16'd5;
    s3 <= ((s3 ^ s2) + (s0 ^ 16'h200f)) ^ 16'h00aa;
  end
  assign y = s2 ^ s3;
endmodule

module near_dup_tile_2(input clk, input [15:0] x, output [15:0] y);
  reg [15:0] s0 = 0, s1 = 0, s2 = 0, s3 = 0;
  always @(posedge clk) begin
    s0 <= ((s0 + x) ^ 16'h3003) + 16'd2;
    s1 <= ((s1 ^ s0) + (x & 16'h30f0)) ^ 16'h0303;
    s2 <= ((s2 + s1) ^ (x + 16'h3300)) + 16'd5;
    s3 <= ((s3 ^ s2) + (s0 ^ 16'h300f)) ^ 16'h00aa;
  end
  assign y = s2 ^ s3;
endmodule

module near_dup_tile_3(input clk, input [15:0] x, output [15:0] y);
  reg [15:0] s0 = 0, s1 = 0, s2 = 0, s3 = 0;
  always @(posedge clk) begin
    s0 <= ((s0 + x) ^ 16'h4004) + 16'd3;
    s1 <= ((s1 ^ s0) + (x & 16'h40f0)) ^ 16'h0404;
    s2 <= ((s2 + s1) ^ (x + 16'h4400)) + 16'd5;
    s3 <= ((s3 ^ s2) + (s0 ^ 16'h400f)) ^ 16'h00aa;
  end
  assign y = s2 ^ s3;
endmodule

module near_dup_tiles(input clk, input [63:0] x, output [63:0] y, output [15:0] dbg);
  near_dup_tile_0 t0(clk, x[15:0],  y[15:0],  dbg);
  near_dup_tile_1 t1(clk, x[31:16], y[31:16]);
  near_dup_tile_2 t2(clk, x[47:32], y[47:32]);
  near_dup_tile_3 t3(clk, x[63:48], y[63:48]);
endmodule
